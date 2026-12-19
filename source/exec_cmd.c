#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <dirent.h>
#include <time.h>
#include <pthread.h>
#include <zlib.h>

#include "saves.h"
#include "menu.h"
#include "common.h"
#include "utils.h"
#include "ps1card.h"
#include "mc_image.h"
#include "mx4sio.h"
#include "udpfs_vfs.h"
#include "ps2icon.h"
#include "web.h"
#include "lan_host.h"

// svpng() writes the PNG to memory (SVPNG_SIZE bytes)
#define SVPNG_OUTPUT uint8_t** png
#define SVPNG_PUT(u) (*(*png)++ = (uint8_t)(u))
#include "svpng.h"

static char host_buf[256];

static int _set_dest_path(char* path, int dest, const char* folder)
{
	switch (dest)
	{
	case STORAGE_MC1:
		sprintf(path, "%s%s", MC1_PATH, folder);
		break;

	case STORAGE_MC0:
		sprintf(path, "%s%s", MC0_PATH, folder);
		break;

	case STORAGE_MASS:
		sprintf(path, "%s%s", USB_PATH, folder);
		break;

	case STORAGE_HOST:
		sprintf(path, "%s%s", HOST_PATH, folder);
		break;

	case STORAGE_MX4SIO:
		// the SD card's "massN:/" unit (it tells the user if the card is gone)
		if (!mx4sio_get_path(path, 32))
			return 0;
		strcat(path, folder);
		break;

	case STORAGE_UDPFS:
		sprintf(path, "%s%s", UDPFS_PATH, folder);

		// brings the network up and looks for the server on first use; if it isn't
		// there the callers' own file errors follow
		if (!udpfs_vfs_connect())
		{
			show_message("%s\n%s", _("UDPFS server not found."), _("Check the network and UDPFSCONFIG.DAT"));
			return 0;
		}
		break;

	default:
		path[0] = 0;
		return 0;
	}

	return 1;
}

// Saves database entry (zip): extracted to storage (CMD_DOWNLOAD_USB) or imported to a Memory Card (CMD_DOWNLOAD_MC)
static void importDbSave(const save_entry_t* entry, const char* file, int dst, int to_storage)
{
	uint8_t* psv_data;
	uint32_t psv_size;
	char path[256];
	int ret;

	snprintf(path, sizeof(path), "%s%s", entry->path, file);

	// Online database: download the save's zip first
	if (entry->flags & SAVE_FLAG_ONLINE)
	{
		if (!http_download(entry->path, file, APOLLO_LOCAL_CACHE "tmpsave.zip", 1))
		{
			show_message("%s\n%s", _("Error downloading save game from:"), path);
			return;
		}
		strcpy(path, APOLLO_LOCAL_CACHE "tmpsave.zip");
	}

	if (to_storage)
	{
		char dst_path[256];

		_set_dest_path(dst_path, dst, (entry->flags & SAVE_FLAG_PS1) ? PS1_SAVES_PATH_USB : PS2_SAVES_PATH_USB);

		if (mkdirs(dst_path) == SUCCESS && extract_zip(path, dst_path))
			show_message("%s\n%s", _("Save game successfully copied to:"), dst_path);
		else
			show_message("%s\n%s", _("Error extracting save game!"), path);

		if (entry->flags & SAVE_FLAG_ONLINE)
			unlink_secure(path);

		return;
	}

	psv_data = extract_psv(path, &psv_size);
	if (entry->flags & SAVE_FLAG_ONLINE)
		unlink_secure(path);

	if (!psv_data)
	{
		show_message("%s\n%s", _("Error extracting PSV data from:"), path);
		return;
	}

	// Process the extracted PSV data
	_set_dest_path(path, dst, "");
	init_progress_bar("Importing save...");
	ret = (entry->flags & SAVE_FLAG_PS1) ? importPS1psv_buffer(psv_data, psv_size, path) : importPSV_buffer(psv_data, psv_size, path);
	free(psv_data);
	end_progress_bar();

	if(ret)
		show_message("%s\n%s", _("Save game successfully imported to:"), path);
	else
		show_message("%s\n%s", _("Error! Export folder is not available:"), path);
}

static uint32_t get_filename_id(const char* dir)
{
	char path[128];
	uint32_t tid = 0;

	do
	{
		tid++;
		snprintf(path, sizeof(path), "%s%08d.zip", dir, tid);
	}
	while (file_exists(path) == SUCCESS);

	return tid;
}

static void zipSave(const save_entry_t* entry, int dst)
{
	char exp_path[256];
	char* export_file;
	char* tmp;
	uint32_t fid;
	int ok;

	_set_dest_path(exp_path, dst, EXPORT_PATH);
	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	init_loading_screen("Exporting save game...");

	fid = get_filename_id(exp_path);
	asprintf(&export_file, "%s%08d.zip", exp_path, fid);

	tmp = strdup(entry->path);
	*strrchr(tmp, '/') = 0;
	*strrchr(tmp, '/') = 0;

	ok = zip_directory(tmp, entry->path, export_file);

	sprintf(export_file, "%s%08x.txt", exp_path, apollo_config.user_id);
	FILE* f = fopen(export_file, "a");
	if (f)
	{
		if (ok) fprintf(f, "%08d.zip=[%s] %s\n", fid, entry->title_id, entry->name);
		fclose(f);
	}

	stop_loading_screen();

	if (ok)
		show_message("%s\n%s%08d.zip", _("Zip file successfully saved to:"), exp_path, fid);
	else
		show_message(_("Error! File %s couldn't be exported"), export_file);

	free(export_file);
	free(tmp);
}

static void copySave(const save_entry_t* save, int dev)
{
	char* copy_path;
	char exp_path[256];
	int ret;

	_set_dest_path(exp_path, dev, PS2_SAVES_PATH_USB);
	if (strncmp(save->path, exp_path, strlen(exp_path)) == 0)
	{
		show_message("%s\n%s", _("Copy operation cancelled!"), _("Same source and destination."));
		return;
	}

	if (mkdirs(exp_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), exp_path);
		return;
	}

	init_loading_screen("Copying files...");

	asprintf(&copy_path, "%s%s/", exp_path, save->dir_name);

	LOG("Copying <%s> to %s...", save->path, copy_path);
	ret = (copy_directory(save->path, save->path, copy_path) == SUCCESS);

	free(copy_path);

	stop_loading_screen();
	if (ret)
		show_message("%s\n%s", _("Files successfully copied to:"), exp_path);
	else
		show_message("%s\n%s", _("Error! Can't copy Save-game folder:"), save->path);
}

static int _copy_save_memcard(const save_entry_t* save, int dev)
{
	char copy_path[256];

	_set_dest_path(copy_path, dev, save->dir_name);
	strcat(copy_path, "/");

	LOG("Copying <%s> to %s...", save->path, copy_path);
	return (copy_directory(save->path, save->path, copy_path) == SUCCESS);
}

static void copySaveMC(const save_entry_t* save, int dev)
{
	//source save is already on HDD
	if (save->flags & SAVE_FLAG_MEMCARD)
	{
		show_message("%s\n%s", _("Copy operation cancelled!"), _("Same source and destination."));
		return;
	}

	init_loading_screen("Copying save game...");
	int ret = _copy_save_memcard(save, dev);
	stop_loading_screen();

	if (ret)
		show_message("%s\nmc%d:/%s", _("Files successfully copied to:"), dev, save->dir_name);
	else
		show_message("%s\n%s", _("Error! Can't copy Save-game folder:"), save->path);
}

static void copyAllSavesMC(const save_entry_t* save, int dev, int all)
{
	char mc_path[32];
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];

	init_progress_bar("Copying all saves...");
	_set_dest_path(mc_path, dev, "");

	LOG("Copying all saves from '%s' to mc%d:/...", save->path, dev);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		update_progress_bar(progress++, list_count(list), item->name);
		if (!all && !(item->flags & SAVE_FLAG_SELECTED))
			continue;

		if ((item->flags & SAVE_FLAG_PS1) || item->type == FILE_TYPE_PS2)
			(_copy_save_memcard(item, dev) ? done++ : err_count++);

		switch (item->type)
		{
		case FILE_TYPE_CBS:
			(importCBS(item->path, mc_path) ? done++ : err_count++);
			break;

		case FILE_TYPE_MAX:
			(importMAX(item->path, mc_path) ? done++ : err_count++);
			break;

		case FILE_TYPE_XPS:
			(importXPS(item->path, mc_path) ? done++ : err_count++);
			break;

		case FILE_TYPE_PSU:
			(importPSU(item->path, mc_path) ? done++ : err_count++);
			break;

		case FILE_TYPE_PSV:
			(importPSV(item->path, mc_path) ? done++ : err_count++);
			break;

		default:
			break;
		}
	}

	end_progress_bar();

	show_message(_("%d/%d Saves copied to Memory Card %d"), done, done+err_count, dev+1);
}

static void copyAllSavesVMC(const save_entry_t* save, int dev, int all)
{
	char mc_path[32];
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];

	init_progress_bar("Copying all saves...");
	_set_dest_path(mc_path, dev, "");

	LOG("Copying all saves from '%s' to mc%d:/...", save->path, dev);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		update_progress_bar(progress++, list_count(list), item->name);
		if (!all && !(item->flags & SAVE_FLAG_SELECTED))
			continue;

		(importVMC(item->dir_name, mc_path) ? done++ : err_count++);
	}

	end_progress_bar();

	show_message(_("%d/%d Saves copied to Memory Card %d"), done, done+err_count, dev+1);
}

static void exportAllSavesVMC(const save_entry_t* save, int dev, int all)
{
	char outPath[256];
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];

	init_progress_bar("Exporting all VMC saves...");
	_set_dest_path(outPath, dev, PS3_SAVES_PATH_USB);
	mkdirs(outPath);

	LOG("Exporting all saves from '%s' to mc%d:/...", save->path, dev);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		update_progress_bar(progress++, list_count(list), item->name);
		if (!all && !(item->flags & SAVE_FLAG_SELECTED))
			continue;

		(vmc_export_psv(item->dir_name, outPath) ? done++ : err_count++);
	}

	end_progress_bar();

	show_message("%d/%d %s\n%s", done, done+err_count, _("Saves exported to:"), outPath);
}

static void extractArchive(const char* file_path)
{
	int ret = 0;
	char exp_path[256];

	strncpy(exp_path, file_path, sizeof(exp_path)-1);
	*strrchr(exp_path, '.') = 0;

	switch (strrchr(file_path, '.')[1])
	{
	case 'z':
	case 'Z':
		/* ZIP */
		strcat(exp_path, "/");
		ret = extract_zip(file_path, exp_path);
		break;

	case 'r':
	case 'R':
		/* RAR */
//		ret = extract_rar(file_path, exp_path);
		break;

	case '7':
		/* 7-Zip */
//		ret = extract_7zip(file_path, exp_path);
		break;

	default:
		break;
	}

	if (ret)
		show_message("%s\n%s", _("All files extracted to:"), exp_path);
	else
		show_message(_("Error: %s couldn't be extracted"), file_path);
}

// ---------------------------------------------------------------------------
// FTP server backups
// ---------------------------------------------------------------------------
// Laid out like the online saves database, so the FTP menu reads it the same way:
//   <ftp_url>FTP_USER_FOLDER{PS1,PS2}/games.txt              TITLEID=Game name
//   <ftp_url>FTP_USER_FOLDER{PS1,PS2}/<TITLEID>/saves.txt    file.zip=[folder] date save name
//   <ftp_url>FTP_USER_FOLDER{PS1,PS2}/<TITLEID>/checksum.sfv file.zip CRC32
//   <ftp_url>FTP_USER_FOLDER{PS1,PS2}/<TITLEID>/icon0.png
//   <ftp_url>FTP_USER_FOLDER{PS1,PS2}/<TITLEID>/<folder>_<date>.zip   the save as .PSV
#define FTP_TMP_GAMES	APOLLO_LOCAL_CACHE "games.ftp"
#define FTP_TMP_SAVES	APOLLO_LOCAL_CACHE "saves.ftp"
#define FTP_TMP_SFV		APOLLO_LOCAL_CACHE "sfv.ftp"
#define FTP_TMP_ICON	APOLLO_LOCAL_CACHE "icon.ftp"

// The saves that can be uploaded: the ones with a .PSV export
int ftp_can_upload(const save_entry_t* save)
{
	if (save->type == FILE_TYPE_PS1)
		return 1;

	return (save->type == FILE_TYPE_PS2 && (save->flags & (SAVE_FLAG_MEMCARD | SAVE_FLAG_VMC)));
}

// Exports the save as a .PSV in the cache; psv gets its path
static int _ftp_export_psv(const save_entry_t* save, char* psv)
{
	get_psv_filename(psv, APOLLO_LOCAL_CACHE, save->dir_name);
	unlink_secure(psv);

	if (save->type == FILE_TYPE_PS1)
		return (save->flags & SAVE_FLAG_VMC) ?
			saveSingleSave(APOLLO_LOCAL_CACHE, save->icon[0], PS1SAVE_PSV) :
			exportPS1psv(save->path, save->dir_name, psv);

	return (save->flags & SAVE_FLAG_VMC) ?
		vmc_export_psv(save->dir_name, APOLLO_LOCAL_CACHE) :
		exportPSV(save->path, APOLLO_LOCAL_CACHE);
}

static uint32_t _file_crc32(const char* path)
{
	uint8_t* data;
	size_t size;
	uint32_t crc;

	if (read_buffer(path, &data, &size) != SUCCESS)
		return 0;

	crc = crc32(0L, data, size);
	free(data);
	return crc;
}

static int _write_text(const char* path, const char* text)
{
	FILE* fp = fopen(path, "w");

	if (!fp)
		return 0;

	fputs(text, fp);
	return (fclose(fp) == 0);
}

static int _upload_save_ftp(const save_entry_t* save)
{
	char base[256], remote[256], psv[256], zip[256], line[512];
	const char* zip_name;
	char* games;
	struct tm t;
	int ret;

	init_loading_screen("Preparing upload...");

	snprintf(base, sizeof(base), "%s" FTP_USER_FOLDER "%s", apollo_config.ftp_url, (save->type == FILE_TYPE_PS1) ? "PS1/" : "PS2/");
	snprintf(remote, sizeof(remote), "%s%s/", base, save->title_id);
	// the games index: a new game also needs its icon and its line
	if (!ftp_download(base, "games.txt", FTP_TMP_GAMES, 0))
		_write_text(FTP_TMP_GAMES, "");

	// <folder>_<date>.zip, with only file-name friendly characters
	gmtime_r(&(time_t){time(NULL)}, &t);
	snprintf(zip, sizeof(zip), APOLLO_LOCAL_CACHE "%s_%d-%02d-%02d-%02d%02d%02d.zip",
		(save->type == FILE_TYPE_PS1) ? save->title_id : save->dir_name,
		t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
	zip_name = strrchr(zip, '/') + 1;
	for (char* c = (char*) zip_name; *c; c++)
		if (!isalnum((uint8_t) *c) && *c != '-' && *c != '_' && *c != '.')
			*c = '_';

	ret = _ftp_export_psv(save, psv) && zip_file(psv, zip);
	unlink_secure(psv);
	stop_loading_screen();

	if (!ret)
	{
		LOG("Error! Couldn't export save: %s", save->dir_name);
		unlink_secure(zip);
		return 0;
	}

	snprintf(line, sizeof(line), "%s=[%s] %d-%02d-%02d %02d:%02d:%02d %s\r\n", zip_name, save->dir_name,
		t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, save->name);
	ret = _write_text(FTP_TMP_SAVES, line);

	snprintf(line, sizeof(line), "%s %08X\n", zip_name, (unsigned int) _file_crc32(zip));
	ret &= _write_text(FTP_TMP_SFV, line);

	ret &= ftp_upload(zip, remote, zip_name, 1);
	unlink_secure(zip);
	if (!ret)
		return 0;

	init_loading_screen("Sync with FTP Server...");
	games = readTextFile(FTP_TMP_GAMES);
	snprintf(line, sizeof(line), "%s=", save->title_id);
	if (!games || strstr(games, line) == NULL)
	{
		uint8_t* png;
		size_t len;

		LOG("Updating games index...");
		// the icon is optional: the FTP menu shows the game without one
		if ((png = save_icon_png(save, NULL, &len)) != NULL)
		{
			if (write_buffer(FTP_TMP_ICON, png, len) == SUCCESS)
				ftp_upload(FTP_TMP_ICON, remote, "icon0.png", 0);
			free(png);
		}

		snprintf(line, sizeof(line), "%s=%s\r\n", save->title_id, save->name);
		ret &= _write_text(FTP_TMP_GAMES, line) && ftp_append(FTP_TMP_GAMES, base, "games.txt");
	}
	free(games);

	ret &= ftp_append(FTP_TMP_SAVES, remote, "saves.txt");
	ret &= ftp_append(FTP_TMP_SFV, remote, "checksum.sfv");
	stop_loading_screen();

	return ret;
}

static void _ftp_cleanup(void)
{
	unlink_secure(FTP_TMP_GAMES);
	unlink_secure(FTP_TMP_SAVES);
	unlink_secure(FTP_TMP_SFV);
	unlink_secure(FTP_TMP_ICON);
}

static int _ftp_ready(void)
{
	if (!apollo_config.ftp_url[0])
	{
		show_message("%s\n\n%s", _("No FTP Server URL set"), _("Set it in Settings > Set FTP Server URL"));
		return 0;
	}

	if (!network_up())
	{
		show_message("%s\n%s", _("Network is not available!"), _("(PS2 Network Adapter and DHCP required)"));
		return 0;
	}

	return 1;
}

static void uploadSaveFTP(const save_entry_t* save)
{
	int ret;

	if (!_ftp_ready() || !show_dialog(DIALOG_TYPE_YESNO, _("Do you want to upload %s?"), save->dir_name))
		return;

	ftp_init();
	ret = _upload_save_ftp(save);
	_ftp_cleanup();
	ftp_end();

	if (ret)
		show_message("%s\n%s", _("Save successfully uploaded:"), save->dir_name);
	else
		show_message("%s\n%s", _("Error! Couldn't upload save:"), save->dir_name);
}

static void uploadSavesFTP(const save_entry_t* bulk)
{
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	list_t *list = ((void**)bulk->dir_name)[0];

	if (!_ftp_ready() || !show_dialog(DIALOG_TYPE_YESNO, _("Do you want to upload the selected saves to FTP?")))
		return;

	ftp_init();
	LOG("Uploading selected saves to FTP server...");
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		if (!(item->flags & SAVE_FLAG_SELECTED) || !ftp_can_upload(item))
			continue;

		(_upload_save_ftp(item)) ? done++ : err_count++;
	}

	_ftp_cleanup();
	ftp_end();

	if (!done && !err_count)
		show_message(_("No saves selected"));
	else
		show_message("%d/%d %s", done, done+err_count, _("Saves uploaded to FTP"));
}

// ---------------------------------------------------------------------------
// Web server
// ---------------------------------------------------------------------------
// The server answers requests from two threads: memory card reads (libmc) and
// the export file are used by one request at a time
static pthread_mutex_t web_lock;

// The formats a save downloads as (each one is the URL's first folder), or NULL if it can't be downloaded
static const char* const* web_save_kinds(const save_entry_t* item)
{
	// exportPSU() and exportPSV() read with libmc: memory card saves only
	static const char* const ps2_mc[] = { "psu", "psv", NULL };
	static const char* const ps1[] = { "mcs", "psv", NULL };
	static const char* const file[] = { "file", NULL };

	switch (item->type)
	{
	case FILE_TYPE_PS2:
		// a save folder on USB isn't offered: copied to and from USB loose,
		// its files can come back broken
		return (item->flags & SAVE_FLAG_MEMCARD) ? ps2_mc : NULL;

	case FILE_TYPE_PS1:
		return ps1;

	case FILE_TYPE_PSV:
	case FILE_TYPE_PSU:
	case FILE_TYPE_MAX:
	case FILE_TYPE_CBS:
	case FILE_TYPE_XPS:
	case FILE_TYPE_MCS:
	case FILE_TYPE_PSX:
	case FILE_TYPE_VMC:
		return file;

	default:
		return NULL;
	}
}

static int web_save_has_kind(const save_entry_t* item, const char* kind)
{
	const char* const* kinds = web_save_kinds(item);

	for (int i = 0; kinds && kinds[i]; i++)
		if (strcmp(kinds[i], kind) == 0)
			return 1;

	return 0;
}

// The save's folder (PS2), file name on the memory card (PS1), or packed file name
static const char* web_save_folder(const save_entry_t* item)
{
	if (web_save_has_kind(item, "file"))
		return (strrchr(item->path, '/') ? strrchr(item->path, '/') + 1 : item->path);

	return item->dir_name;
}

// The download's file name: letters, digits, '-', '_' and '.' only
static void web_save_filename(const save_entry_t* item, const char* kind, char* out, size_t len)
{
	char psv[128];
	const char* name = web_save_folder(item);
	size_t i;

	if (strcmp(kind, "psv") == 0)
	{
		get_psv_filename(psv, "", item->dir_name);
		name = psv;
	}

	for (i = 0; name && name[i] && i < len - 5; i++)
		out[i] = (isalnum((uint8_t) name[i]) || name[i] == '-' || name[i] == '_' || name[i] == '.') ? name[i] : '_';

	if (!i)
		out[i++] = '_';

	out[i] = 0;
	if (strcmp(kind, "file") != 0 && strcmp(kind, "psv") != 0)
		snprintf(out + i, len - i, ".%s", kind);
}

// 1 if the save has an icon the web page can show
static int web_save_has_icon(const save_entry_t* item)
{
	return (item->type == FILE_TYPE_PS1) || (item->type == FILE_TYPE_PS2 && item->icon && item->icon[0]);
}

// The save's icon as a malloc'd PNG, or NULL: PS2 saves get the 3D model
// rendered like in the save list, PS1 saves their 16x16 icon. lock (if any) is
// held while the save is read.
uint8_t* save_icon_png(const save_entry_t* item, pthread_mutex_t* lock, size_t* png_len)
{
	uint8_t iconsys[PS2ICON_SYS_SIZE], hdr[0x100];
	uint8_t *data = NULL, *rgba = NULL, *out, *p;
	char path[256];
	size_t len = 0;
	int size, has_sys = 0, ok = 0;

	if (lock)
		pthread_mutex_lock(lock);

	if (item->flags & SAVE_FLAG_VMC)
		// a save on the open virtual memory card
		rgba = (item->type == FILE_TYPE_PS1) ? getIconRGBA(item->icon[0], 0) : loadVmcIcon(item->dir_name, item->icon);

	else if (item->type == FILE_TYPE_PS2)
	{
		// the save's icon.sys has the lights the model is shaded with
		snprintf(path, sizeof(path), "%sicon.sys", item->path);
		has_sys = (read_file(path, iconsys, sizeof(iconsys)) == 0);

		snprintf(path, sizeof(path), "%s%s", item->path, item->icon);
		ok = (read_buffer(path, &data, &len) == 0);
	}
	else
	{
		snprintf(path, sizeof(path), "%s%s", item->path, item->dir_name);
		ok = (read_file(path, hdr, sizeof(hdr)) == 0);
	}

	if (lock)
		pthread_mutex_unlock(lock);

	if (ok && item->type == FILE_TYPE_PS2)
	{
		rgba = ps2IconRender(data, len, has_sys ? iconsys : NULL);
		free(data);
	}
	else if (ok)
		rgba = decodeIconRGBA(hdr, 0);

	if (!rgba)
		return NULL;

	size = (item->type == FILE_TYPE_PS2) ? PS2ICON_SIZE : 16;
	len = SVPNG_SIZE(size, size);
	if ((p = out = malloc(len)) != NULL)
		svpng(&p, size, size, rgba, 1);

	free(rgba);
	*png_len = len;
	return out;
}

static int web_save_icon(const save_entry_t* item, web_response_t* res)
{
	size_t len;
	uint8_t* png;

	if (!web_save_has_icon(item) || (png = save_icon_png(item, &web_lock, &len)) == NULL)
		return 0;

	snprintf(res->type, sizeof(res->type), ".png");
	res->data = (char*) png;
	res->size = len;
	return 1;
}

// Uploads go to memory cards only (not to USB save folders)
static int web_can_upload(const web_saves_t* web)
{
	return (strncmp(web->bulk->path, "mc", 2) == 0);
}

// POST /upload: each file is saved to the cache, imported to the memory card, and removed
static int web_saves_upload(web_saves_t* web, web_request_t* req, web_response_t* res)
{
	char *buf = NULL, *esc, tmp[256], name[65];
	const char* msg;
	size_t len = 0;
	web_part_t part;
	int ret = 0, type, flags;

	esc = web_html_escape(web->bulk->path);
	web_printf(&buf, &len, WEB_PAGE_HEAD "<h2>Upload to %s</h2><ul>", esc ? esc : "");
	free(esc);

	if (req->content_length > WEB_UPLOAD_MAX)
	{
		web_printf(&buf, &len, "<li>Error: the upload is larger than %d MB</li>", WEB_UPLOAD_MAX / (1024*1024));
		goto done;
	}

	while ((ret = web_multipart_next(req, &part)) == 1)
	{
		const char* ext = strrchr(part.filename, '.');

		if (!part.filename[0])
			continue;

		// the extension tells get_packed_save_info() the format
		if (!ext || strlen(ext) > 4)
			msg = "not a supported save file";
		else
		{
			snprintf(tmp, sizeof(tmp), WEB_UPLOAD_FILE "%s", ext);
			memset(name, 0, sizeof(name));

			pthread_mutex_lock(&web_lock);
			if (!web_multipart_save(req, tmp))
				msg = "upload failed";
			else if ((flags = get_packed_save_info(tmp, &type, name)) == 0)
				msg = "not a supported save file";
			else if (import_packed_save(tmp, type, flags, name, web->bulk->path))
			{
				msg = "imported";
				web->imported++;
			}
			else
				msg = "import failed (not a valid save, or not enough free space)";

			remove(tmp);
			pthread_mutex_unlock(&web_lock);
		}

		esc = web_html_escape(part.filename);
		web_printf(&buf, &len, "<li>%s: %s</li>", esc ? esc : "", msg);
		free(esc);
	}

	if (ret < 0)
		web_printf(&buf, &len, "<li>Error: the upload was cut short, or isn't a file upload form</li>");

done:
	if (!buf || !web_printf(&buf, &len, "</ul><p>The PS2 shows new saves after the web server is stopped.</p>"
		"<p><a href=\"/\">Back to the save list</a></p></body></html>"))
	{
		free(buf);
		return 0;
	}

	snprintf(res->type, sizeof(res->type), ".html");
	res->data = buf;
	res->size = len;
	return 1;
}

static int web_saves_index(const web_saves_t* web, web_response_t* res)
{
	char *buf = NULL, *name, *id, *folder;
	char fname[64];
	const char* const* kinds;
	list_node_t *node;
	save_entry_t *item;
	size_t len = 0;
	int i = 0;

	name = web_html_escape(web->bulk->path);
	web_printf(&buf, &len, WEB_PAGE_HEAD "<h2>Index of %s</h2>%s<table><thead><tr><th>Icon</th><th>Name</th><th>Title ID</th><th>Folder</th><th>Download</th></tr></thead><tbody>",
		name ? name : "", web_can_upload(web) ? WEB_UPLOAD_FORM : "");
	free(name);

	for (node = list_head(web->list); buf && (item = list_get(node)); node = list_next(node), i++)
	{
		if ((kinds = web_save_kinds(item)) == NULL)
			continue;

		name = web_html_escape(item->name);
		id = web_html_escape(item->title_id);
		folder = web_html_escape(web_save_folder(item));

		if (web_save_has_icon(item))
			// icons load only when asked for: one request per save is a lot for the server
			web_printf(&buf, &len, "<tr><td><button type=\"button\" id=\"btn%d\" onclick=\"show(%d)\">Show Icon</button><img id=\"img%d\" alt=\"\"%s></td>",
				i, i, i, (item->type == FILE_TYPE_PS1) ? " class=\"ps1\"" : "");
		else
			web_printf(&buf, &len, "<tr><td></td>");

		web_printf(&buf, &len, "<td>%s</td><td>%s</td><td>%s</td><td>", name ? name : "", id ? id : "", folder ? folder : "");

		// one link per format: ".psu .PSV", or the file's own name
		for (int k = 0; kinds[k]; k++)
		{
			web_save_filename(item, kinds[k], fname, sizeof(fname));
			web_printf(&buf, &len, "%s<a href=\"/%s/%d/%s\" download>%s</a>", k ? " " : "",
				kinds[k], i, fname, (strcmp(kinds[k], "file") == 0) ? fname : strrchr(fname, '.'));
		}
		web_printf(&buf, &len, "</td></tr>");

		free(name);
		free(id);
		free(folder);
	}

	if (!buf || !web_printf(&buf, &len, "</tbody></table>" WEB_PAGE_TAIL))
	{
		free(buf);
		return 0;
	}

	snprintf(res->type, sizeof(res->type), ".html");
	res->data = buf;
	res->size = len;

	return 1;
}

// http://ps2-ip:8080/                     save list
// http://ps2-ip:8080/psu/<n>/<name>.psu   memory card save <n> as .PSU
// http://ps2-ip:8080/mcs/<n>/<name>.mcs   PS1 save <n> as .MCS
// http://ps2-ip:8080/psv/<n>/<name>.PSV   memory card save <n> or PS1 save <n> as a signed .PSV (PS3 name)
// http://ps2-ip:8080/file/<n>/<name>      save file <n> (USB: .PSU, .PSV, .MAX, ...) as it is
// http://ps2-ip:8080/icon/<n>/icon0.png   save <n>'s icon
// POST http://ps2-ip:8080/upload          save files to import (memory card lists only)
static int webSavesHandler(web_request_t* req, web_response_t* res, void* usr_data)
{
	web_saves_t* web = usr_data;
	save_entry_t* item;
	const char* kind;
	const char* out = WEB_EXPORT_FILE;
	char want[8], psv[256];
	uint8_t* data;
	size_t size;
	int id, ret = 0;

	if (req->method == WEB_METHOD_POST)
		return (strcmp(req->resource, "/upload") == 0 && web_can_upload(web)) ? web_saves_upload(web, req, res) : 0;

	if (strcmp(req->resource, "/") == 0 || strcmp(req->resource, "/index.html") == 0)
		return web_saves_index(web, res);

	if (sscanf(req->resource, "/%7[a-z]/%d/", want, &id) != 2 || id < 0 ||
		(item = list_get_item(web->list, id)) == NULL || web_save_kinds(item) == NULL)
		return 0;

	if (strcmp(want, "icon") == 0)
		return web_save_icon(item, res);

	if (!web_save_has_kind(item, want))
		return 0;
	kind = want;

	// the server sends the file itself
	if (strcmp(kind, "file") == 0)
	{
		res->data = strdup(item->path);
		return (res->data != NULL);
	}

	pthread_mutex_lock(&web_lock);
	remove(WEB_EXPORT_FILE);

	if (strcmp(kind, "psu") == 0)
		ret = exportPSU(item->path, WEB_EXPORT_FILE);

	else if (strcmp(kind, "mcs") == 0)
		ret = exportMCS(item->path, item->dir_name, WEB_EXPORT_FILE);

	else if (strcmp(kind, "psv") == 0 && item->type == FILE_TYPE_PS1)
		ret = exportPS1psv(item->path, item->dir_name, WEB_EXPORT_FILE);

	else if (strcmp(kind, "psv") == 0)
	{
		// exportPSV() names the file itself, in the folder it's given (no
		// rename(): the cache may be in RAM, which doesn't support it)
		get_psv_filename(psv, APOLLO_LOCAL_CACHE, item->dir_name);
		out = psv;
		remove(out);
		ret = exportPSV(item->path, APOLLO_LOCAL_CACHE);
	}

	if (ret && read_buffer(out, &data, &size) == 0)
	{
		res->data = (char*) data;
		res->size = size;
		snprintf(res->type, sizeof(res->type), ".%s", kind);
	}
	else
		ret = 0;

	remove(out);
	pthread_mutex_unlock(&web_lock);

	LOG("Web server: %s %s", req->resource, ret ? "exported" : "failed");
	return ret;
}

static void enableWebServer(web_handler_t handler, void* data, int port)
{
	char ip[16] = "";

	if (!network_up())
	{
		show_message("%s\n%s", _("Error starting Web Server!"), _("(PS2 Network Adapter and DHCP required)"));
		return;
	}

	network_get_ip(ip, sizeof(ip));
	LOG("Starting local web server %s:%d ...", ip, port);

	pthread_mutex_init(&web_lock, NULL);
	if (web_server_start(port, handler, data))
	{
		show_message("%s\nhttp://%s:%d/\n\n%s", _("Web Server on:"), ip, port, _("Press OK to stop the Server."));
		web_server_stop();
	}
	else
		show_message(_("Error starting Web Server!"));

	pthread_mutex_destroy(&web_lock);
}

// A packed save file (see get_packed_save_info) -> memory card. `name` is the
// PS1 save's name on the card. Shows no dialogs: the web server uses it too.
static int import_packed_save(const char* path, int type, int flags, const char* name, const char* mc_path)
{
	switch (type)
	{
	case FILE_TYPE_CBS:
		return importCBS(path, mc_path);

	case FILE_TYPE_MAX:
		return importMAX(path, mc_path);

	case FILE_TYPE_XPS:
		return importXPS(path, mc_path);

	case FILE_TYPE_PSU:
		return importPSU(path, mc_path);

	case FILE_TYPE_PSV:
		return (flags & SAVE_FLAG_PS1) ? importPS1psv(path, mc_path, name) : importPSV(path, mc_path);

	case FILE_TYPE_MCS:
		return importPS1mcs(path, mc_path, name);

	case FILE_TYPE_PSX:
		return importPS1psx(path, mc_path, name);

	default:
		return 0;
	}
}

static void importSave(const save_entry_t* save, const char* mc_path)
{
	int ret;

	LOG("Importing save game '%s'... {%s}", save->path, mc_path);
	init_progress_bar("Importing save...");

	ret = import_packed_save(save->path, save->type, save->flags, save->dir_name, mc_path);

	end_progress_bar();

	if (ret)
		show_message(_("Save successfully imported to %s"), mc_path);
	else
		show_message(_("Error: save couldn't be imported"));
}

static void copyAllSavesUSB(const save_entry_t* save, int dev, int all)
{
	char dst_path[256];
	char copy_path[256];
	int done = 0, err_count = 0;
	uint64_t progress = 0;
	list_node_t *node;
	save_entry_t *item;
	list_t *list = ((void**)save->dir_name)[0];

	_set_dest_path(dst_path, dev, (save->flags & SAVE_FLAG_PS1) ? PS1_SAVES_PATH_USB : PS2_SAVES_PATH_USB);
	if (!list || mkdirs(dst_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Folder is not available:"), dst_path);
		return;
	}

	init_progress_bar("Copying all saves...");

	LOG("Copying all saves to '%s'...", dst_path);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		update_progress_bar(progress++, list_count(list), item->name);
		if (!all && !(item->flags & SAVE_FLAG_SELECTED))
			continue;

		snprintf(copy_path, sizeof(copy_path), "%s%s/", dst_path, item->dir_name);
		if (item->flags & SAVE_FLAG_PS1 && !(item->flags & SAVE_FLAG_PS1CARD))
			strchr(copy_path, '2')[0] = '1';
		LOG("Copying <%s> to %s...", item->path, copy_path);

		if (item->flags & SAVE_FLAG_PS1CARD)
		{
			char src_path[256];

			strcat(copy_path, item->dir_name);
			snprintf(src_path, sizeof(src_path), "%s%s", item->path, item->dir_name);
			(copy_file(src_path, copy_path) == SUCCESS) ? done++ : err_count++;
			continue;
		}

		if ((item->flags & SAVE_FLAG_PS1) || item->type == FILE_TYPE_PS2)
			(copy_directory(item->path, item->path, copy_path) == SUCCESS) ? done++ : err_count++;
	}

	end_progress_bar();
	show_message("%d/%d %s\n%s", done, done+err_count, _("Saves copied to:"), dst_path);
}

static void* ps2_host_callback(int id, uint32_t* size);

static void hostSavesLAN(void)
{
	char ip[16] = "", sys_name[64];
	int ps2, ps1, ok;

	if (!network_up())
	{
		show_message("%s\n%s", _("Network is not available!"), _("(PS2 Network Adapter and DHCP required)"));
		return;
	}
	network_get_ip(ip, sizeof(ip));

	// the PS2 has no system name: empty, unless the host callback gets one
	snprintf(sys_name, sizeof(sys_name), "%s", (char*) ps2_host_callback(APOLLO_HOST_SYS_NAME, NULL));

	init_loading_screen("Reading saves...");
	ok = lan_host_start(sys_name);
	stop_loading_screen();

	if (!ok)
	{
		show_message(_("Error starting Web Server!"));
		return;
	}

	lan_host_count(&ps2, &ps1);
	LOG("LAN host on http://%s:8080/db/", ip);
	show_message("%s\n%s %s\n\nPS2: %d  PS1: %d\n\n%s\n%s",
		_("Sharing saves on the LAN."), _("Host IP:"), ip, ps2, ps1,
		_("Other Apollo apps can now connect to this system."), _("Press OK to stop the Server."));

	init_loading_screen("Stopping server...");
	lan_host_stop();
	stop_loading_screen();
}

// Asks for the IP of a host that discovery didn't find, prefilled with this
// system's subnet ("192.168.1."). The port and path are always the standard
// ones (see lan_host_url_ip). Returns 1 with the IP, as a.b.c.d, in `ip`.
static int ask_host_ip(char* ip, size_t len)
{
	char text[32] = "", url[64];
	unsigned int a, b, c, d;
	char* dot;

	if (lan_local_ip(text, sizeof(text)) && (dot = strrchr(text, '.')) != NULL)
		dot[1] = 0;
	else
		text[0] = 0;

	if (!osk_dialog_get_text(_("Enter the host's IP address"), text, sizeof(text)))
		return 0;

	if (!lan_host_url_ip(text, url, sizeof(url)) || sscanf(text, "%u.%u.%u.%u", &a, &b, &c, &d) != 4)
	{
		show_message("%s\n%s", _("Error! Invalid IP address:"), text);
		return 0;
	}

	snprintf(ip, len, "%u.%u.%u.%u", a, b, c, d);
	return 1;
}

#define LAN_MAX_HOSTS   8

// Finds the Apollo hosts on the LAN and lets the user pick one. The menu then
// opens the save database on that host (see lan_connect_request).
static void connectLAN(void)
{
	lan_disc_host_t hosts[LAN_MAX_HOSTS];
	char labels[LAN_MAX_HOSTS][96];
	const char* opts[LAN_MAX_HOSTS + 2];
	char sys_name[64], url[256], ip[16];
	int n, sel, ok, port = LAN_HOST_PORT;

	if (!network_up())
	{
		show_message("%s\n%s", _("Network is not available!"), _("(PS2 Network Adapter and DHCP required)"));
		return;
	}

	snprintf(sys_name, sizeof(sys_name), "%s", (char*) ps2_host_callback(APOLLO_HOST_SYS_NAME, NULL));

	init_loading_screen("Searching for hosts...");
	n = lan_find_hosts(sys_name, hosts, LAN_MAX_HOSTS);
	stop_loading_screen();

	if (n < 0)
	{
		show_message("%s\n%s", _("Network is not available!"), _("(PS2 Network Adapter and DHCP required)"));
		return;
	}

	for (int i = 0; i < n; i++)
	{
		char name[48] = "", plat[8] = "?";

		lan_disc_get_field(hosts[i].info, "name", name, sizeof(name));
		lan_disc_get_field(hosts[i].info, "plat", plat, sizeof(plat));
		LOG("[LAN client] %s: %s", hosts[i].ip, hosts[i].info);

		if (name[0])
			snprintf(labels[i], sizeof(labels[i]), "%s - %.28s (%s)", hosts[i].ip, name, plat);
		else
			snprintf(labels[i], sizeof(labels[i]), "%s (%s)", hosts[i].ip, plat);
		opts[i] = labels[i];
	}
	opts[n] = _("Enter host IP manually");
	opts[n + 1] = NULL;

	// the list always ends with "Enter host IP manually": with no host found
	// (discovery blocked on this network: AP or client isolation, a guest
	// network...) it's the only option
	sel = show_multi_dialog(opts, _("Select a host"));

	if (sel < 0)
		return;

	// the last option: a host's IP, typed in
	if (sel == n)
	{
		if (!ask_host_ip(ip, sizeof(ip)) || !lan_host_url_ip(ip, url, sizeof(url)))
			return;
		port = LAN_HOST_PORT;
	}
	else
	{
		char p[8] = "8080";

		lan_disc_get_field(hosts[sel].info, "port", p, sizeof(p));
		port = atoi(p);
		snprintf(ip, sizeof(ip), "%s", hosts[sel].ip);
		if (!lan_host_url(&hosts[sel], url, sizeof(url)))
			return;
	}

	if (strlen(url) >= sizeof(lan_db_url))
		return;

	// a system that answers discovery may still not serve saves (another
	// program on the port, a firewall): check before leaving this menu
	init_loading_screen("Connecting...");
	{
		// a short TCP connect first: some systems' HTTP downloads can't time
		// out while connecting (PS3: curl's sockets stay blocking)
		ok = lan_disc_tcp_check(ip, port, 3000) &&
			http_download(url, "", APOLLO_LOCAL_CACHE "lanhost.html", 0);
	}
	stop_loading_screen();
	unlink_secure(APOLLO_LOCAL_CACHE "lanhost.html");

	if (!ok)
	{
		show_message("%s\n%s", _("Error! The host isn't answering:"), url);
		return;
	}

	LOG("[LAN client] connecting to %s", url);
	strcpy(lan_db_url, url);
	lan_connect_request = 1;
}

static void* ps2_host_callback(int id, uint32_t* size)
{
	memset(host_buf, 0, sizeof(host_buf));

	switch (id)
	{
	case APOLLO_HOST_TEMP_PATH:
		return APOLLO_LOCAL_CACHE;

	case APOLLO_HOST_DATA_PATH:
		// where [python:] codes import modules from (its python/ folder)
		return (void*) getPythonDataPath();

	case APOLLO_HOST_LAN_ADDR:
		if (1)//(sceWlanGetEtherAddr(host_buf) < 0)
			LOG("Error getting LAN Ethernet Address");

		if (size) *size = 6;
		return host_buf;
	}

	if (size) *size = 1;
	return host_buf;
}

static int psp_is_decrypted(list_t* list, const char* fname)
{
	list_node_t *node;

	for (node = list_head(list); node; node = list_next(node))
		if (strcmp(list_get(node), fname) == 0)
			return 1;

	return 0;
}

// VMC save files are dumped to a temp file, as their names might not be valid on disk
static void _vmc_tmp_path(const save_entry_t *entry, const char* filename, char* path, size_t len)
{
	uint32_t hash = apollo_hash_fnv1((uint8_t*) entry->dir_name, strlen(entry->dir_name), 0x811C9DC5);

	hash = apollo_hash_fnv1((uint8_t*) filename, strlen(filename), hash);
	snprintf(path, len, APOLLO_LOCAL_CACHE "%08lX.VMC", (unsigned long) hash);
}

static int _vmc_is_dumped(list_t* list, const char* fname)
{
	list_node_t *node;

	for (node = list_head(list); node; node = list_next(node))
		if (strcmp(list_get(node), fname) == 0)
			return 1;

	return 0;
}

static int _vmc_dump_file(const save_entry_t *entry, const char* filename, const char* path)
{
	uint8_t* data;
	size_t size;
	int ret;

	LOG("Dumping VMC save file '%s/%s' to '%s'", entry->dir_name, filename, path);
	if (!vmc_read_save_file(entry, filename, &data, &size))
		return 0;

	ret = (write_buffer(path, data, size) == SUCCESS);
	free(data);

	return ret;
}

static int _vmc_inject_file(const save_entry_t *entry, const char* filename, const char* path)
{
	uint8_t* data;
	size_t size;
	int ret;

	LOG("Injecting '%s' to VMC save '%s/%s'...", path, entry->dir_name, filename);
	if (read_buffer(path, &data, &size) != SUCCESS)
		return 0;

	ret = vmc_write_save_file(entry, filename, data, size);
	free(data);

	return ret;
}

static int apply_cheat_patches(const save_entry_t* entry)
{
	int ret = 1;
	char tmpfile[256];
	char* filename;
	code_entry_t* code;
	list_node_t* node;
	list_t* decrypted_files = list_alloc();
	uint8_t key[16];
	list_t* vmc_files = list_alloc();

	init_loading_screen("Applying changes...");

	for (node = list_head(entry->codes); (code = list_get(node)); node = list_next(node))
	{
		if (!code->activated || (code->flags & APOLLO_CODE_FLAG_DISABLED) ||
			(code->type != PATCH_GAMEGENIE && code->type != PATCH_BSD && code->type != PATCH_PYTHON))
			continue;

		LOG("Active code: [%s]", code->name);

		if (strrchr(code->file, '\\'))
			filename = strrchr(code->file, '\\')+1;
		else
			filename = code->file;

		// PS1 VMC saves are a single file, named after the save
		if (entry->flags & SAVE_FLAG_VMC && entry->type != FILE_TYPE_PS2 && !strstr(code->file, "~extracted\\"))
			filename = entry->dir_name;

		else if (strchr(filename, '*'))
		{
			option_value_t* optval = list_get_item(code->options[0].opts, code->options[0].sel);
			filename = optval->name;
		}

		if (strstr(code->file, "~extracted\\"))
			snprintf(tmpfile, sizeof(tmpfile), "%s[%s]%s", APOLLO_LOCAL_CACHE, entry->title_id, filename);
		else if (entry->flags & SAVE_FLAG_VMC)
		{
			_vmc_tmp_path(entry, filename, tmpfile, sizeof(tmpfile));
			if (!_vmc_is_dumped(vmc_files, filename))
			{
				if (!_vmc_dump_file(entry, filename, tmpfile))
				{
					LOG("Error: failed to dump (%s)", filename);
					code->activated = 0;
					ret = 0;
					continue;
				}
				list_append(vmc_files, strdup(filename));
			}
		}
		else
		{
			snprintf(tmpfile, sizeof(tmpfile), "%s%s", entry->path, filename);
			LOG("Decrypting file '%s'", tmpfile);

if(0)//			if (entry->flags & SAVE_FLAG_PSP && !psp_is_decrypted(decrypted_files, filename))
			{
if(0)//				if (get_psp_save_key(entry, key) && psp_DecryptSavedata(entry->path, tmpfile, key))
				{
					LOG("Decrypted PSP file '%s'", filename);
					list_append(decrypted_files, strdup(filename));
				}
				else
				{
					LOG("Error: failed to decrypt (%s)", filename);
					ret = 0;
					continue;
				}
			}
		}

		if (!apollo_apply_code(tmpfile, code, &ps2_host_callback))
		{
			LOG("Error: failed to apply (%s)", code->name);
			ret = 0;
		}

		code->activated = 0;
	}

	for (node = list_head(decrypted_files); (filename = list_get(node)); node = list_next(node))
	{
		LOG("Encrypting '%s'...", filename);
if(0)//		if (!get_psp_save_key(entry, key) || !psp_EncryptSavedata(entry->path, filename, key))
		{
			LOG("Error: failed to encrypt (%s)", filename);
			ret = 0;
		}

		free(filename);
	}

	list_free(decrypted_files);

	// Write the patched files back to the memory card
	for (node = list_head(vmc_files); (filename = list_get(node)); node = list_next(node))
	{
		_vmc_tmp_path(entry, filename, tmpfile, sizeof(tmpfile));
		if (!_vmc_inject_file(entry, filename, tmpfile))
		{
			LOG("Error: failed to inject (%s)", filename);
			ret = 0;
		}

		unlink_secure(tmpfile);
		free(filename);
	}
	list_free(vmc_files);

	apollo_free_var_list();
	stop_loading_screen();

	return ret;
}

// Copy protection changes; returns 0 if one failed
static int apply_save_patches(save_entry_t* entry)
{
    int ret = 1;
    code_entry_t* code;
    list_node_t* node;

    for (node = list_head(entry->codes); (code = list_get(node)); node = list_next(node))
    {
        if (!code->activated || code->type != PATCH_SFO)
            continue;

        LOG("Active: [%s]", code->name);
        code->activated = 0;

        // SFO_UNLOCK_COPY toggles: locked saves are unlocked, and the other way
        int lock = !(entry->flags & SAVE_FLAG_LOCKED);
        if (!set_save_protection(entry, lock))
        {
            ret = 0;
            continue;
        }

        // the option now offers the opposite, and the save list shows the
        // new state once it's reloaded
        entry->flags = lock ? (entry->flags | SAVE_FLAG_LOCKED) : (entry->flags & ~SAVE_FLAG_LOCKED);
        entry->flags |= SAVE_FLAG_UPDATED;

        free(code->name);
        asprintf(&code->name, "%c %s", CHAR_TAG_LOCKED, lock ? _("Remove copy protection (unlock save)") : _("Add copy protection (lock save)"));
    }

    return ret;
}

static void resignSave(save_entry_t* entry)
{
    if (!apply_save_patches(entry))
    {
        show_message(_("Error! Copy protection of %s couldn't be changed"), entry->dir_name);
        return;
    }

    LOG("Applying cheats to '%s'...", entry->name);
    if (!apply_cheat_patches(entry))
        show_message(_("Error! Cheat codes couldn't be applied"));
    else
        show_message(_("Save %s successfully modified!"), entry->dir_name);

    // VMC changes are written to the card image when leaving the save
    if (entry->flags & SAVE_FLAG_VMC)
        entry->flags |= SAVE_FLAG_UPDATED;
}

static int deleteSave(const save_entry_t* save)
{
	char path[256];
	int ret = 0;

	if (!show_dialog(DIALOG_TYPE_YESNO, _("Do you want to delete %s?"), save->dir_name))
		return 0;

	if (save->flags & SAVE_FLAG_VMC)
		ret = (save->flags & SAVE_FLAG_PS1) ? formatSave(save->icon[0]) : vmc_delete_save(save->dir_name);

	else if (save->flags & SAVE_FLAG_PACKED)
		ret = (remove(save->path) == SUCCESS);

	else if (save->flags & SAVE_FLAG_MEMCARD)
	{
		if (save->flags & SAVE_FLAG_PS1CARD)
		{
			snprintf(path, sizeof(path), "%s%s", save->path, save->dir_name);
			ret = (remove(path) == SUCCESS);
		}
		else
		{
			clean_directory(save->path);
			ret = (remove(save->path) == SUCCESS);
		}
	}
	else if (save->flags & SAVE_FLAG_PS1|SAVE_FLAG_PS2)
	{
		clean_directory(save->path);
		ret = (remove(save->path) == SUCCESS);
	}

	if (ret)
		show_message("%s\n%s", _("Save successfully deleted:"), save->dir_name);
	else
		show_message("%s\n%s", _("Error! Couldn't delete save:"), save->dir_name);

	return ret;
}

static void exportAllSaves(const save_entry_t* save, int dev, int all)
{
	struct tm t;
	char outPath[256];
	int done = 0, err_count = 0;
	list_node_t *node;
	save_entry_t *item;
	uint64_t progress = 0;
	list_t *list = ((void**)save->dir_name)[0];

	init_progress_bar("Exporting all saves...");
	_set_dest_path(outPath, dev, (save->flags & SAVE_FLAG_PS1) ? PS1_SAVES_PATH_USB : PS2_SAVES_PATH_USB);
	mkdirs(outPath);

	LOG("Exporting all saves from '%s' to %s...", save->path, outPath);
	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		update_progress_bar(progress++, list_count(list), item->name);
		if (!(all || item->flags & SAVE_FLAG_SELECTED))
			continue;

		gmtime_r(&(time_t){time(NULL)}, &t);
		sprintf(strrchr(outPath, '/'), "/%s_%d-%02d-%02d_%02d%02d%02d.%s", item->title_id,
			t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec,
			(item->type == FILE_TYPE_PS1) ? "mcs" : "psu");

		switch (item->type)
		{
		case FILE_TYPE_PS1:
			(exportMCS(item->path, item->dir_name, outPath) ? done++ : err_count++);
			break;
		
		case FILE_TYPE_PS2:
			(exportPSU(item->path, outPath) ? done++ : err_count++);
			break;
		}

	}

	end_progress_bar();

	*strrchr(outPath, '/') = 0;
	show_message("%d/%d %s\n%s", done, done+err_count, _("Saves exported to:"), outPath);
}

static void export_ps2save(const save_entry_t* save, int type, int dst_id)
{
	int ret = 0;
	char outPath[256];
	struct tm t;

	_set_dest_path(outPath, dst_id, (type == FILE_TYPE_PSV) ? PS3_SAVES_PATH_USB : PS2_SAVES_PATH_USB);
	mkdirs(outPath);
	if (type != FILE_TYPE_PSV)
	{
		// build file path
		gmtime_r(&(time_t){time(NULL)}, &t);
		sprintf(strrchr(outPath, '/'), "/%s_%d-%02d-%02d_%02d%02d%02d.", save->title_id,
			t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
	}
	init_progress_bar("Exporting save...");

	switch (type)
	{
	case FILE_TYPE_CBS:
		strcat(outPath, "cbs");
		ret = exportCBS(save->path, outPath, save->name);
		break;

	case FILE_TYPE_PSV:
		ret = exportPSV(save->path, outPath);
		break;

	case FILE_TYPE_PSU:
		strcat(outPath, "psu");
		ret = exportPSU(save->path, outPath);
		break;

	default:
		break;
	}
	end_progress_bar();

	if (ret)
		show_message("%s\n%s", _("Save successfully exported to:"), outPath);
	else
		show_message("%s\n%s", _("Error exporting save:"), save->path);
}

static void export_vmcsave(const save_entry_t* save, int type, int dst_id)
{
	int ret = 0;
	char outPath[256];
	struct tm t;

	_set_dest_path(outPath, dst_id, (type == FILE_TYPE_PSV) ? PS3_SAVES_PATH_USB : PS2_SAVES_PATH_USB);
	mkdirs(outPath);
	if (type != FILE_TYPE_PSV)
	{
		// build file path
		gmtime_r(&(time_t){time(NULL)}, &t);
		sprintf(strrchr(outPath, '/'), "/%s_%d-%02d-%02d_%02d%02d%02d.psu", save->title_id,
			t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
	}

	init_progress_bar("Exporting save ...");
	switch (type)
	{
	case FILE_TYPE_PSV:
		ret = vmc_export_psv(save->dir_name, outPath);
		break;

	case FILE_TYPE_PSU:
		ret = vmc_export_psu(save->dir_name, outPath);
		break;

	default:
		break;
	}
	end_progress_bar();

	if (ret)
		show_message("%s\n%s", _("Save successfully exported to:"), outPath);
	else
		show_message("%s\n%s", _("Error exporting save:"), save->path);
}

static void exportVmc1Save(const save_entry_t* save, int type, int dst_id)
{
	char outPath[256];
	struct tm t;

	_set_dest_path(outPath, dst_id, (type == PS1SAVE_PSV) ? PS3_SAVES_PATH_USB : PS1_SAVES_PATH_USB);
	mkdirs(outPath);
	if (type != PS1SAVE_PSV)
	{
		// build file path
		gmtime_r(&(time_t){time(NULL)}, &t);
		sprintf(strrchr(outPath, '/'), "/%s_%d-%02d-%02d_%02d%02d%02d.%s", save->title_id,
			t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec,
			(type == PS1SAVE_MCS) ? "mcs" : "psx");
	}

	if (saveSingleSave(outPath, save->icon[0], type))
		show_message("%s\n%s", _("Save successfully exported to:"), outPath);
	else
		show_message("%s\n%s", _("Error exporting save:"), save->path);
}

static void export_ps1vmc(const char* vm1_file, int dst, int vmp)
{
	char dstfile[256];
	char dst_path[256];

	_set_dest_path(dst_path, dst, IMP_PS1VMC_PATH_USB);
	if (mkdirs(dst_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), dst_path);
		return;
	}

	snprintf(dstfile, sizeof(dstfile), "%s%s.%s", dst_path, vm1_file, vmp ? "VMP" : "VM1");

	if (saveMemoryCard(dstfile, vmp ? PS1CARD_VMP : PS1CARD_RAW, 0))
		show_message("%s\n%s", _("Memory card successfully exported to:"), dstfile);
	else
		show_message(_("Error! Failed to export PS1 memory card"));
}

static void dumpMemoryCard(const save_entry_t* save, int dst, int type)
{
	struct tm t;
	char dst_path[256];
	int ret, port = save->path[2] - '0';
	uint32_t ecc_errors = 0;
	const char* ext = (type == CMD_DUMP_MC_PS1) ? "MCR" : (type == CMD_DUMP_MC_PS2) ? "PS2" : "VMC";

	_set_dest_path(dst_path, dst, (type == CMD_DUMP_MC_PS1) ? IMP_PS1VMC_PATH_USB : IMP_PS2VMC_PATH_USB);
	if (mkdirs(dst_path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Export folder is not available:"), dst_path);
		return;
	}

	gmtime_r(&(time_t){time(NULL)}, &t);
	snprintf(dst_path + strlen(dst_path), sizeof(dst_path) - strlen(dst_path), "MC%d_%d-%02d-%02d_%02d%02d%02d.%s",
		port, t.tm_year+1900, t.tm_mon+1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, ext);

	if (type == CMD_DUMP_MC_PS1)
		ret = mc_dump_ps1_image(port, dst_path);
	else
		ret = mc_dump_ps2_image(port, dst_path, type == CMD_DUMP_MC_PS2, &ecc_errors);

	if (ret == MC_IMG_OK && ecc_errors)
		show_message("%s\n%s\n\n%s %u\n%s", _("Memory Card dumped to:"), dst_path, _("Warning! Pages with ECC errors (saved as read):"), (unsigned int) ecc_errors);
	else if (ret == MC_IMG_OK)
		show_message("%s\n%s", _("Memory Card successfully dumped to:"), dst_path);
	else
		show_message("%s mc%d:\n%s", _("Error! Failed to dump"), port, mc_image_error(ret));
}

static void restoreMemoryCard(const char* image, int dst)
{
	int ret, port = (dst == STORAGE_MC1) ? 1 : 0;
	mc_image_info_t info;

	if ((ret = mc_check_ps2_restore(port, image, &info)) != MC_IMG_OK)
	{
		show_message("%s mc%d:\n%s", _("Error! Can't write image to"), port, mc_image_error(ret));
		return;
	}

	if (!show_dialog(DIALOG_TYPE_YESNO, "mc%d: %s\n%s\n\n%s", port, _("ALL data will be replaced by:"), image, _("This cannot be undone. Continue?")))
		return;

	ret = mc_restore_ps2_image(port, image);
	if (ret == MC_IMG_OK)
		show_message(_("Memory Card image successfully written to mc%d:"), port);
	else
		show_message("%s mc%d:\n%s\n\n%s", _("Error writing image to"), port, mc_image_error(ret), _("The Memory Card contents are now incomplete!"));
}

static void import_save2vmc(const char* src, int type)
{
	int ret = 0;

	init_progress_bar("Importing save ...");
	switch (type)
	{
	case FILE_TYPE_PSV:
		ret = vmc_import_psv(src);
		break;

	case FILE_TYPE_PSU:
		ret = vmc_import_psu(src);
		break;

	case FILE_TYPE_XPS:
		ret = vmc_import_xps(src);
		break;

	case FILE_TYPE_MAX:
		ret = vmc_import_max(src);
		break;

	case FILE_TYPE_CBS:
		ret = vmc_import_cbs(src);
		break;

	default:
		break;
	}
	end_progress_bar();

	if (ret)
		show_message("%s\n%s", _("Successfully imported to VMC:"), src);
	else
		show_message("%s\n%s", _("Error importing save:"), src);
}

static void copyVmcSave(const save_entry_t* save, const char* mc_path)
{
	init_progress_bar("Copying save game...");
	int ret = (dir_exists(mc_path) == SUCCESS) && importVMC(save->dir_name, mc_path);
	end_progress_bar();

	if (ret)
		show_message("%s\n%s%s", _("Files successfully copied to:"), mc_path, save->dir_name);
	else
		show_message("%s\n%s", _("Error! Can't copy Save-game folder:"), save->path);
}

static int _copy_save_file(const char* src_path, const char* dst_path, const char* filename)
{
	char src[256], dst[256];

	snprintf(src, sizeof(src), "%s%s", src_path, filename);
	snprintf(dst, sizeof(dst), "%s%s", dst_path, filename);

	return (copy_file(src, dst) == SUCCESS);
}

static void exportSaveFile(const save_entry_t* entry, const char* filename)
{
	char path[256];

	snprintf(path, sizeof(path), APOLLO_USER_PATH "%s/", entry->title_id);
	mkdirs(path);

	LOG("Decrypt '%s%s' to '%s'...", entry->path, filename, path);

	if (_copy_save_file(entry->path, path, filename))
	{
		strlcat(path, filename, sizeof(path));
if(0)//		if (entry->flags & SAVE_FLAG_PSP && !psp_DecryptSavedata(entry->path, path, key))
			show_message(_("Error! File %s couldn't be exported"), filename);

		show_message("%s\n%s", _("File successfully exported to:"), path);
	}
	else
		show_message(_("Error! File %s couldn't be exported"), filename);
}

static void importSaveFile(const save_entry_t* entry, const char* filename)
{
	char path[256];

	snprintf(path, sizeof(path), APOLLO_USER_PATH "%s/%s", entry->title_id, filename);
	if (file_exists(path) != SUCCESS)
	{
		show_message("%s\n%s", _("Error! Can't find save-game file:"), path);
		return;
	}

	snprintf(path, sizeof(path), APOLLO_USER_PATH "%s/", entry->title_id);
	LOG("Encrypt '%s%s' to '%s'...", path, filename, entry->path);

	if (_copy_save_file(path, entry->path, filename))
	{
if(0)//		if (entry->flags & SAVE_FLAG_PSP && !psp_EncryptSavedata(entry->path, filename, key))
			show_message(_("Error! File %s couldn't be imported"), filename);

		show_message("%s\n%s%s", _("File successfully imported to:"), entry->path, filename);
	}
	else
		show_message(_("Error! File %s couldn't be imported"), filename);
}

// Downloads a URL typed with the on-screen keyboard to the root of a storage device
static void downloadLink(int dst)
{
	char url[256] = "http://";
	char out_path[256];
	char name[256];
	const char *host, *file;

	if (!osk_dialog_get_text(_("Download URL"), url, sizeof(url)))
		return;

	// the file name is the last part of the URL path, without a query or fragment
	// ("http://host/dir/file.zip?x=1" -> "file.zip")
	host = strstr(url, "://");
	host = host ? host + 3 : url;
	snprintf(name, sizeof(name), "%.*s", (int) strcspn(host, "?#"), host);
	file = strrchr(name, '/');

	if (!file || !file[1])
	{
		show_message("%s\n%s", _("Error! The URL has no file name:"), url);
		return;
	}

	if (!_set_dest_path(out_path, dst, file + 1))
		return;

	if (http_download(url, NULL, out_path, 1))
		show_message("%s\n%s", _("File successfully downloaded to:"), out_path);
	else
		show_message(_("Error! File couldn't be downloaded"));
}

void execCodeCommand(code_entry_t* code, const char* codecmd)
{
	option_value_t* optval;

	switch (codecmd[0])
	{
		case CMD_EXPORT_DATA_FILE:
			optval = list_get_item(code->options[0].opts, code->options[0].sel);
			exportSaveFile(selected_entry, optval->name);
			code->activated = 0;
			break;

		case CMD_DOWNLOAD_USB:
		case CMD_DOWNLOAD_MC:
			importDbSave(selected_entry, code->file, codecmd[1], codecmd[0] == CMD_DOWNLOAD_USB);
			code->activated = 0;
			break;

		case CMD_EXPORT_ZIP_USB:
			zipSave(selected_entry, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_COPY_SAVE_USB:
			copySave(selected_entry, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_COPY_SAVE_HDD:
			copySaveMC(selected_entry, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_EXP_PS2SAVE:
			export_ps2save(selected_entry, code->options[0].id, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_EXP_VMC2SAVE:
			export_vmcsave(selected_entry, code->options[0].id, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_IMP_VMC2SAVE:
			import_save2vmc(code->file, codecmd[1]);
			selected_entry->flags |= SAVE_FLAG_UPDATED;
			code->activated = 0;
			break;

		case CMD_EXP_PS1SAVE:
		case CMD_EXP_VMC1SAVE:
			exportVmc1Save(selected_entry, code->options[0].id, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_IMP_VMC1SAVE:
			if (openSingleSave(code->file, (int*) host_buf))
				show_message("%s\n%s", _("Save successfully imported:"), code->file);
			else
				show_message("%s\n%s", _("Error! Couldn't import save:"), code->file);

			selected_entry->flags |= SAVE_FLAG_UPDATED;
			code->activated = 0;
			break;

		case CMD_EXP_PS1_VM1:
		case CMD_EXP_PS1_VMP:
			export_ps1vmc(code->file, codecmd[1], codecmd[0] == CMD_EXP_PS1_VMP);
			code->activated = 0;
			break;

		case CMD_COPY_SAVES_USB:
		case CMD_COPY_ALL_SAVES_USB:
			copyAllSavesUSB(selected_entry, codecmd[1], codecmd[0] == CMD_COPY_ALL_SAVES_USB);
			code->activated = 0;
			break;

		case CMD_IMP_SAVE_MC:
			importSave(selected_entry, codecmd[1] ? MC1_PATH : MC0_PATH);
			code->activated = 0;
			break;

		case CMD_RESIGN_SAVE:
			resignSave(selected_entry);
			code->activated = 0;
			break;

		case CMD_DELETE_SAVE:
			if (deleteSave(selected_entry))
				selected_entry->flags |= SAVE_FLAG_UPDATED;
			else
				code->activated = 0;
			break;

		case CMD_COPY_SAVE_VMC:
			copyVmcSave(selected_entry, codecmd[1] ? MC1_PATH : MC0_PATH);
			code->activated = 0;
			break;

		case CMD_EXPORT_SAVES:
		case CMD_EXPORT_ALL_SAVES:
			exportAllSaves(selected_entry, codecmd[1], codecmd[0] == CMD_EXPORT_ALL_SAVES);
			code->activated = 0;
			break;

		case CMD_COPY_SAVES_HDD:
		case CMD_COPY_ALL_SAVES_HDD:
			copyAllSavesMC(selected_entry, codecmd[1], codecmd[0] == CMD_COPY_ALL_SAVES_HDD);
			code->activated = 0;
			break;

		case CMD_COPY_SAVES_VMC:
		case CMD_COPY_ALL_SAVES_VMC:
			copyAllSavesVMC(selected_entry, codecmd[1], codecmd[0] == CMD_COPY_ALL_SAVES_VMC);
			code->activated = 0;
			break;

		case CMD_EXP_SAVES_VMC:
		case CMD_EXP_ALL_SAVES_VMC:
			exportAllSavesVMC(selected_entry, codecmd[1], codecmd[0] == CMD_COPY_ALL_SAVES_VMC);
			code->activated = 0;
			break;

		case CMD_DUMP_MC_PS2:
		case CMD_DUMP_MC_VMC:
		case CMD_DUMP_MC_PS1:
			dumpMemoryCard(selected_entry, codecmd[1], codecmd[0]);
			code->activated = 0;
			break;

		case CMD_RESTORE_MC:
			restoreMemoryCard(selected_entry->path, codecmd[1]);
			code->activated = 0;
			break;

		case CMD_UPLOAD_SAVE:
			uploadSaveFTP(selected_entry);
			code->activated = 0;
			break;

		case CMD_UPLOAD_SAVES:
			uploadSavesFTP(selected_entry);
			code->activated = 0;
			break;

		case CMD_SAVE_WEBSERVER:
			{
				web_saves_t web = { selected_entry, ((void**)selected_entry->dir_name)[0], 0 };
				enableWebServer(webSavesHandler, &web, WEB_SERVER_PORT);

				// saves were uploaded: re-read the list
				if (web.imported)
					selected_entry->flags |= SAVE_FLAG_UPDATED;
			}
			code->activated = 0;
			break;

		case CMD_IMPORT_DATA_FILE:
			optval = list_get_item(code->options[0].opts, code->options[0].sel);
			importSaveFile(selected_entry, optval->name);
			code->activated = 0;
			break;

		case CMD_EXTRACT_ARCHIVE:
			extractArchive(code->file);
			code->activated = 0;
			break;
		case CMD_URL_DOWNLOAD:
			downloadLink(codecmd[1]);
			code->activated = 0;
			break;
		case CMD_NET_WEBSERVER:
			{
				// the Memory Cards and USB, and the MX4SIO SD card if its driver is loaded
				static char sd[16];
				static const char* devices[] = { "mc0:", "mc1:", "mass:", NULL, NULL };

				devices[3] = NULL;
				if (mx4sio_is_loaded() && mx4sio_get_path(sd, sizeof(sd)) && strncmp(sd, "mass0:", 6) != 0)
				{
					if (strchr(sd, '/'))
						*strchr(sd, '/') = 0;
					devices[3] = sd;
				}

				web_set_root_devices(devices);
				enableWebServer(web_simple_handler, NULL, WEB_SERVER_PORT);
				web_set_root_devices(NULL);
			}
			code->activated = 0;
			break;

		case CMD_NET_LAN_HOST:
			hostSavesLAN();
			code->activated = 0;
			break;

		case CMD_NET_LAN_CONNECT:
			connectLAN();
			code->activated = 0;
			break;
		default:
			break;
	}

	return;
}
