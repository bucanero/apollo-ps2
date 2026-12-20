#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <time.h>
#include <dirent.h>
#include <libmc.h>

#include <zip.h>
#include "saves.h"
#include "mx4sio.h"
#include "udpfs_vfs.h"
#include "common.h"
#include "settings.h"
#include "utils.h"
#include "mcio.h"
#include "ps1card.h"

#define UTF8_CHAR_STAR		"\xE2\x98\x85"

#define CHAR_ICON_NET		"\x09"
#define CHAR_ICON_ZIP		"\x0C"
#define CHAR_ICON_VMC		"\x04"
#define CHAR_ICON_COPY		"\x0B"
#define CHAR_ICON_SIGN		"\x06"
#define CHAR_ICON_USER		"\x07"
#define CHAR_ICON_LOCK		"\x08"
#define CHAR_ICON_WARN		"\x0F"
#define CHAR_ICON_PACK		"\x0E"


/*
 * Function:		endsWith()
 * File:			saves.c
 * Project:			Apollo PS3
 * Description:		Checks to see if a ends with b
 * Arguments:
 *	a:				String
 *	b:				Potential end
 * Return:			pointer if true, NULL if false
 */
static char* endsWith(const char * a, const char * b)
{
	int al = strlen(a), bl = strlen(b);
    
	if (al < bl)
		return NULL;

	a += (al - bl);
	while (*a)
		if (toupper(*a++) != toupper(*b++)) return NULL;

	return (char*) (a - bl);
}

/*
 * Function:		readFile()
 * File:			saves.c
 * Project:			Apollo PS3
 * Description:		reads the contents of a file into a new buffer
 * Arguments:
 *	path:			Path to file
 * Return:			Pointer to the newly allocated buffer
 */
char * readTextFile(const char * path)
{
	FILE *f = fopen(path, "rb");

	if (!f)
		return NULL;

	fseek(f, 0, SEEK_END);
	long fsize = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (fsize <= 0)
	{
		fclose(f);
		return NULL;
	}

	char * string = malloc(fsize + 1);
	fread(string, fsize, 1, f);
	fclose(f);

	string[fsize] = 0;

	return string;
}

static code_entry_t* _createCmdCode(uint8_t type, const char* name, char code)
{
	code_entry_t* entry = (code_entry_t *)calloc(1, sizeof(code_entry_t));
	entry->type = type;
	entry->name = strdup(name);
	asprintf(&entry->codes, "%c", code);

	return entry;
}

// A command with an icon and its (translated) text
static code_entry_t* _createIconCode(uint8_t type, const char* icon, const char* text, char code)
{
	code_entry_t* entry = _createCmdCode(type, "", code);

	free(entry->name);
	asprintf(&entry->name, "%s %s", icon, text);
	return entry;
}

// A section title in a code list: "----- * title * -----"
static code_entry_t* _createHeaderCode(const char* title)
{
	code_entry_t* entry = _createCmdCode(PATCH_NULL, "", CMD_CODE_NULL);

	free(entry->name);
	asprintf(&entry->name, "----- " UTF8_CHAR_STAR " %s " UTF8_CHAR_STAR " -----", title);
	return entry;
}

static option_entry_t* _initOptions(int count)
{
	option_entry_t* options = (option_entry_t*)calloc(count, sizeof(option_entry_t));

	for(int i = 0; i < count; i++)
	{
		options[i].sel = -1;
		options[i].opts = list_alloc();
	}

	return options;
}

static option_entry_t* _createMcOptions(int count, const char* name, char value)
{
	option_value_t* optval;
	option_entry_t* options = _initOptions(count);

	optval = malloc(sizeof(option_value_t));
	asprintf(&optval->name, "%s (%s)", name, MC0_PATH);
	asprintf(&optval->value, "%c%c", value, STORAGE_MC0);
	list_append(options[0].opts, optval);

	// the MX4SIO driver takes Memory Card slot 2 until the next IOP reset
	if (mx4sio_is_loaded())
		return options;

	optval = malloc(sizeof(option_value_t));
	asprintf(&optval->name, "%s (%s)", name, MC1_PATH);
	asprintf(&optval->value, "%c%c", value, STORAGE_MC1);
	list_append(options[0].opts, optval);

	return options;
}

// The MX4SIO SD card is offered as a destination only once its driver is loaded
// (MX4SIO selected as the External Saves source): loading it would take Memory
// Card slot 2 away in the middle of a copy from mc1:
static void _appendMx4sioOption(list_t* opts, const char* name, char value)
{
	option_value_t* optval;

	if (!mx4sio_is_loaded())
		return;

	optval = malloc(sizeof(option_value_t));
	asprintf(&optval->name, "%s (%s)", name, MX4SIO_PATH);
	asprintf(&optval->value, "%c%c", value, STORAGE_MX4SIO);
	list_append(opts, optval);
}

// The UDPFS server is always offered as a destination: it is looked up (and the
// network brought up) when the option is used, see _set_dest_path() in exec_cmd.c
static void _appendUdpfsOption(list_t* opts, const char* name, char value)
{
	option_value_t* optval;

	optval = malloc(sizeof(option_value_t));
	asprintf(&optval->name, "%s (%s)", name, UDPFS_PATH);
	asprintf(&optval->value, "%c%c", value, STORAGE_UDPFS);
	list_append(opts, optval);
}

static option_entry_t* _createExtOptions(int count, const char* name, char value)
{
	option_value_t* optval;
	option_entry_t* options = _initOptions(count);

	optval = malloc(sizeof(option_value_t));
	asprintf(&optval->name, "%s (%s)", name, USB_PATH);
	asprintf(&optval->value, "%c%c", value, STORAGE_MASS);
	list_append(options[0].opts, optval);

	optval = malloc(sizeof(option_value_t));
	asprintf(&optval->name, "%s (%s)", name, HOST_PATH);
	asprintf(&optval->value, "%c%c", value, STORAGE_HOST);
	list_append(options[0].opts, optval);

	_appendMx4sioOption(options[0].opts, name, value);
	_appendUdpfsOption(options[0].opts, name, value);

	return options;
}

static save_entry_t* _createSaveEntry(uint16_t flag, const char* name)
{
	save_entry_t* entry = (save_entry_t *)calloc(1, sizeof(save_entry_t));
	entry->flags = flag;
	entry->name = strdup(name);

	return entry;
}

// A save list entry with an icon and its (translated) text
static save_entry_t* _createIconEntry(uint16_t flag, const char* icon, const char* text)
{
	save_entry_t* entry = _createSaveEntry(flag, "");

	free(entry->name);
	asprintf(&entry->name, "%s %s", icon, text);
	return entry;
}

static void _walk_dir_list(const char* startdir, const char* inputdir, const char* mask, list_t* list)
{
	char fullname[256];	
	struct dirent *dirp;
	int len = strlen(startdir);
	DIR *dp = opendir(inputdir);

	if (!dp) {
		LOG("Failed to open input directory: '%s'", inputdir);
		return;
	}

	while ((dirp = readdir(dp)) != NULL)
	{
		if ((strcmp(dirp->d_name, ".")  == 0) || (strcmp(dirp->d_name, "..") == 0) ||
			(strcmp(dirp->d_name, "ICON0.PNG") == 0) || (strcmp(dirp->d_name, "PARAM.SFO") == 0) || (strcmp(dirp->d_name,"PIC1.PNG") == 0) ||
			(strcmp(dirp->d_name, "icon.sys") == 0) || (strcmp(dirp->d_name, "SND0.AT3") == 0))
			continue;

		snprintf(fullname, sizeof(fullname), "%s%s", inputdir, dirp->d_name);

		if (wildcard_match_icase(dirp->d_name, mask))
		{
			//LOG("Adding file '%s'", fullname+len);
			list_append(list, strdup(fullname+len));
		}
	}
	closedir(dp);
}

static option_entry_t* _getFileOptions(const char* save_path, const char* mask, uint8_t is_cmd)
{
	char *filename;
	list_t* file_list;
	list_node_t* node;
	option_value_t* optval;
	option_entry_t* opt;

	LOG("Loading filenames {%s} from '%s'...", mask, save_path);

	file_list = list_alloc();
	_walk_dir_list(save_path, save_path, mask, file_list);

	if (!list_count(file_list))
	{
		is_cmd = 0;
		asprintf(&filename, CHAR_ICON_WARN " --- %s%s --- " CHAR_ICON_WARN, save_path, mask);
		list_append(file_list, filename);
	}

	opt = _initOptions(1);

	for (node = list_head(file_list); (filename = list_get(node)); node = list_next(node))
	{
		LOG("Adding '%s' (%s)", filename, mask);

		optval = malloc(sizeof(option_value_t));
		optval->name = filename;

		if (is_cmd)
			asprintf(&optval->value, "%c", is_cmd);
		else
			asprintf(&optval->value, "%s", mask);

		list_append(opt[0].opts, optval);
	}

	list_free(file_list);

	return opt;
}

// Copy protection toggle (PS2 saves on a memory card or VMC), applied with
// "Apply Changes" like the cheats
static void _addProtectionCommands(save_entry_t* save)
{
	code_entry_t* cmd;

	cmd = _createHeaderCode(_("Copy Protection"));
	list_append(save->codes, cmd);

	if (save->flags & SAVE_FLAG_LOCKED)
		cmd = _createIconCode(PATCH_SFO, CHAR_ICON_LOCK, _("Remove copy protection (unlock save)"), SFO_UNLOCK_COPY);
	else
		cmd = _createIconCode(PATCH_SFO, CHAR_ICON_LOCK, _("Add copy protection (lock save)"), SFO_UNLOCK_COPY);

	list_append(save->codes, cmd);
}

static void _addBackupCommands(save_entry_t* item)
{
	code_entry_t* cmd;
	const char* filter = (item->flags & SAVE_FLAG_PS1) ? item->dir_name : "*";

	cmd = _createHeaderCode(_("File Backup"));
	list_append(item->codes, cmd);

	if (item->flags & SAVE_FLAG_PS2)
	{
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy save files"), CMD_CODE_NULL);
		cmd->options_count = 1;
		cmd->options = (item->flags & SAVE_FLAG_MEMCARD) ?
			_createExtOptions(1, _("Copy Save to Mass Storage"), CMD_COPY_SAVE_USB) :
			_createMcOptions(1, _("Copy Save to Memory Card"), CMD_COPY_SAVE_HDD);
		list_append(item->codes, cmd);

		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_ZIP, _("Export save files to Zip"), CMD_CODE_NULL);
		cmd->options_count = 1;
		cmd->options = _createExtOptions(1, _("Export Zip to Mass Storage"), CMD_EXPORT_ZIP_USB);
		list_append(item->codes, cmd);
	}

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export single save files"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _getFileOptions(item->path, filter, CMD_EXPORT_DATA_FILE);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Import single save files"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _getFileOptions(item->path, filter, CMD_IMPORT_DATA_FILE);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_SIGN, _("Hex Edit save game files"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _getFileOptions(item->path, filter, CMD_HEX_EDIT_FILE);
	list_append(item->codes, cmd);
}

static option_entry_t* _getSaveTitleIDs(const char* title_id)
{
	option_value_t* optval;
	option_entry_t* opt;
	char tmp[16];
	const char *ptr;
	const char *tid = NULL;//get_game_title_ids(title_id);

	if (!tid)
		tid = title_id;

	LOG("Adding TitleIDs=%s", tid);
	opt = _initOptions(1);

	ptr = tid;
	while (*ptr++)
	{
		if ((*ptr == '/') || (*ptr == 0))
		{
			memset(tmp, 0, sizeof(tmp));
			strncpy(tmp, tid, ptr - tid);
			optval = malloc(sizeof(option_value_t));
			asprintf(&optval->name, "%s", tmp);
			asprintf(&optval->value, "%c", SFO_CHANGE_TITLE_ID);
			list_append(opt[0].opts, optval);
			tid = ptr+1;
		}
	}

	return opt;
}

// "Upload save backup to FTP", once an FTP server is set
static void _addFtpUploadCommand(save_entry_t* save)
{
	if (!apollo_config.ftp_url[0] || !ftp_can_upload(save))
		return;

	list_append(save->codes, _createIconCode(PATCH_COMMAND, CHAR_ICON_NET, _("Upload save backup to FTP"), CMD_UPLOAD_SAVE));
}

static void add_ps1_commands(save_entry_t* save)
{
	char path[256];
	code_entry_t* cmd;

	cmd = _createHeaderCode(_("Save Game Backup"));
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save to .MCS format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export .MCS to Storage"), (save->flags & SAVE_FLAG_VMC) ? CMD_EXP_VMC1SAVE : CMD_EXP_PS1SAVE);
	cmd->options[0].id = PS1SAVE_MCS;
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save to .PSX format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export .PSX to Storage"), (save->flags & SAVE_FLAG_VMC) ? CMD_EXP_VMC1SAVE : CMD_EXP_PS1SAVE);
	cmd->options[0].id = PS1SAVE_AR;
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save to .PSV format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export .PSV to Storage"), (save->flags & SAVE_FLAG_VMC) ? CMD_EXP_VMC1SAVE : CMD_EXP_PS1SAVE);
	cmd->options[0].id = PS1SAVE_PSV;
	list_append(save->codes, cmd);

	_addFtpUploadCommand(save);
}

static void add_ps2_commands(save_entry_t* item)
{
	code_entry_t* cmd;

	cmd = _createHeaderCode(_("Save Game Backup"));
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save to .PSU format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export .PSU to Storage"), (item->flags & SAVE_FLAG_VMC) ? CMD_EXP_VMC2SAVE : CMD_EXP_PS2SAVE);
	cmd->options[0].id = FILE_TYPE_PSU;
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save to .PSV format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export .PSV to Storage"), (item->flags & SAVE_FLAG_VMC) ? CMD_EXP_VMC2SAVE : CMD_EXP_PS2SAVE);
	cmd->options[0].id = FILE_TYPE_PSV;
	list_append(item->codes, cmd);

	_addFtpUploadCommand(item);

	if (item->flags & SAVE_FLAG_VMC)
		return;

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save to .CBS format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export .CBS to Storage"), CMD_EXP_PS2SAVE);
	cmd->options[0].id = FILE_TYPE_CBS;
	list_append(item->codes, cmd);

	return;
}

static option_entry_t* get_file_entries(const char* path, const char* mask)
{
	return _getFileOptions(path, mask, CMD_CODE_NULL);
}

#ifdef APOLLO_EMBEDDED_PATCHES
// PS1 + PS2 .savepatch files from apollo-patches, and the Python modules their
// codes import (in python/), zipped at build time (see CMakeLists.txt)
extern const uint8_t _binary_patches_zip_start;
extern const uint8_t _binary_patches_zip_size;

static zip_t* openEmbeddedPatches(void)
{
	zip_source_t* src;
	zip_t* archive;

	// The archive is read in place from the ELF (freep = 0)
	src = zip_source_buffer_create(&_binary_patches_zip_start, (zip_uint64_t)(uintptr_t) &_binary_patches_zip_size, 0, NULL);
	if (!src)
		return NULL;

	if ((archive = zip_open_from_source(src, ZIP_RDONLY, NULL)) == NULL)
		zip_source_free(src);

	return archive;
}

// Reads an entry whole, as a 0-terminated buffer to free
static char* readZipEntry(zip_t* archive, zip_uint64_t index, zip_uint64_t size)
{
	zip_file_t* zf;
	char* data;

	if ((zf = zip_fopen_index(archive, index, 0)) == NULL)
		return NULL;

	data = malloc(size + 1);
	if (data && zip_fread(zf, data, size) == (zip_int64_t) size)
		data[size] = 0;
	else
	{
		free(data);
		data = NULL;
	}
	zip_fclose(zf);

	return data;
}

static char* readEmbeddedPatch(const char* name)
{
	zip_t* archive;
	zip_stat_t st;
	char* data = NULL;

	if ((archive = openEmbeddedPatches()) == NULL)
		return NULL;

	if (zip_stat(archive, name, ZIP_FL_NOCASE, &st) == 0)
		data = readZipEntry(archive, st.index, st.size);

	// closing the archive frees the source too
	zip_close(archive);
	return data;
}

// Writes the embedded python/ modules to dst_path; returns how many
static int extractEmbeddedPython(const char* dst_path)
{
	zip_t* archive;
	zip_stat_t st;
	zip_int64_t n;
	char path[256];
	char* data;
	int count = 0;

	if ((archive = openEmbeddedPatches()) == NULL)
		return 0;

	// fails without USB storage, where the cache folder is kept in RAM
	mkdirs(dst_path);

	n = zip_get_num_entries(archive, 0);
	for (zip_int64_t i = 0; i < n; i++)
	{
		if (zip_stat_index(archive, i, 0, &st) != 0 || strncmp(st.name, "python/", 7) != 0 || !st.name[7])
			continue;

		snprintf(path, sizeof(path), "%s%s", dst_path, st.name + 7);
		if ((data = readZipEntry(archive, i, st.size)) != NULL)
		{
			if (write_buffer(path, (uint8_t*) data, st.size) == SUCCESS)
				count++;
			free(data);
		}
	}

	zip_close(archive);
	LOG("Unpacked %d embedded Python modules to %s", count, dst_path);
	return count;
}
#endif

/*
 * Loads a title's .savepatch: the data folder (USB) first, then an Apollo
 * disc, then the set embedded in the ELF. Returns a text buffer to free, or
 * NULL. The location found is written to path, for the log.
 */
char* readSavePatch(const char* title_id, char* path, size_t len)
{
	char* buffer;

	snprintf(path, len, APOLLO_DATA_PATH "%s.savepatch", title_id);
	if ((buffer = readTextFile(path)) != NULL)
		return buffer;

	snprintf(path, len, DISC_PATCH_PATH "%s.savepatch", title_id);
	if ((buffer = readTextFile(path)) != NULL)
		return buffer;

#ifdef APOLLO_EMBEDDED_PATCHES
	snprintf(path, len, "%s.savepatch", title_id);
	if ((buffer = readEmbeddedPatch(path)) != NULL)
	{
		snprintf(path, len, "(embedded) %s.savepatch", title_id);
		return buffer;
	}
#endif

	return NULL;
}

/*
 * The folder [python:] codes import their modules from: apollo-lib adds
 * "python" to it. Same order as readSavePatch(): the data folder (USB), an
 * Apollo disc, then the modules embedded in the ELF. MicroPython reads modules
 * as files, so the embedded ones are unpacked to the cache folder (kept in RAM
 * without USB storage). That's ~20 KB, redone each time: apollo-lib asks once
 * per Apply, and the RAM cache may have dropped them since.
 */
const char* getPythonDataPath(void)
{
	if (dir_exists(APOLLO_DATA_PATH "python") == SUCCESS)
		return APOLLO_DATA_PATH;

	if (dir_exists(DISC_PATCH_PATH "python") == SUCCESS)
		return DISC_PATCH_PATH;

#ifdef APOLLO_EMBEDDED_PATCHES
	if (extractEmbeddedPython(APOLLO_LOCAL_CACHE "python/") > 0)
		return APOLLO_LOCAL_CACHE;
#endif

	return APOLLO_DATA_PATH;
}

/*
 * VMC saves live inside the open memory card image, not as files on disk.
 * A PS1 save is a single data file (the save itself, named after it), while
 * a PS2 save is a folder of files. The PS1 save's first slot is kept in icon[0].
 */
int vmc_read_save_file(const save_entry_t* save, const char* filename, uint8_t** data, size_t* size)
{
	int fd, r;
	uint32_t len;
	char path[256];
	struct io_dirent dirent;

	switch (save->type)
	{
	case FILE_TYPE_PS1:
		// Save data without the 128-byte directory header
		*data = getSaveBytes((uint8_t) save->icon[0], &len);
		*size = len - PS1CARD_HEADER_SIZE;
		memmove(*data, *data + PS1CARD_HEADER_SIZE, *size);
		return 1;

	case FILE_TYPE_PS2:
		snprintf(path, sizeof(path), "%s/%s", save->dir_name, filename);
		if (mcio_mcStat(path, &dirent) < 0)
			return 0;

		fd = mcio_mcOpen(path, sceMcFileAttrReadable | sceMcFileAttrFile);
		if (fd < 0)
			return 0;

		*size = dirent.stat.size;
		*data = malloc(*size + 1);
		r = mcio_mcRead(fd, *data, *size);
		mcio_mcClose(fd);

		if (r != (int) *size)
		{
			LOG("Error: can't read '%s' (%d)", path, r);
			free(*data);
			return 0;
		}
		return 1;
	}

	return 0;
}

static int _vmc2_write_file(const char* path, const uint8_t* data, size_t size, int create)
{
	int fd, r;

	fd = mcio_mcOpen(path, (create ? sceMcFileCreateFile : 0) | sceMcFileAttrWriteable | sceMcFileAttrFile);
	if (fd < 0)
		return 0;

	r = mcio_mcWrite(fd, (void*) data, size);

	// Closing flushes the card cache, which can fail on its own
	if (mcio_mcClose(fd) != sceMcResSucceed)
		return 0;

	return (r == (int) size);
}

int vmc_write_save_file(const save_entry_t* save, const char* filename, const uint8_t* data, size_t size)
{
	int ret;
	char path[256];
	uint8_t* backup;
	size_t backup_size;
	struct io_dirent dirent, newent;

	switch (save->type)
	{
	case FILE_TYPE_PS1:
		return setRawSaveBytes((uint8_t) save->icon[0], data, size);

	case FILE_TYPE_PS2:
		snprintf(path, sizeof(path), "%s/%s", save->dir_name, filename);
		if (mcio_mcStat(path, &dirent) < 0)
			return 0;

		if (dirent.stat.size == size)
			return _vmc2_write_file(path, data, size, 0);

		// mcio can't truncate: replace the file, keeping its attributes and dates
		if (!vmc_read_save_file(save, filename, &backup, &backup_size))
			return 0;

		LOG("Replacing '%s' (%d -> %d bytes)", path, dirent.stat.size, (int) size);
		mcio_mcRemove(path);
		ret = _vmc2_write_file(path, data, size, 1);
		if (!ret)
		{
			LOG("Error: can't write '%s', restoring it", path);
			mcio_mcRemove(path);
			_vmc2_write_file(path, backup, backup_size, 1);
		}
		free(backup);

		if (mcio_mcStat(path, &newent) == sceMcResSucceed)
		{
			memcpy(&newent.stat.ctime, &dirent.stat.ctime, sizeof(struct sceMcStDateTime));
			memcpy(&newent.stat.mtime, &dirent.stat.mtime, sizeof(struct sceMcStDateTime));
			newent.stat.mode = dirent.stat.mode;
			newent.stat.attr = dirent.stat.attr;
			mcio_mcSetStat(path, &newent);
		}
		return ret;
	}

	return 0;
}

// PS1 saves have a single data file: the save name stored on the memory card
static option_entry_t* _getVmc1FileOptions(const char* save_name, const char* mask, uint8_t is_cmd)
{
	option_value_t* optval;
	option_entry_t* opt = _initOptions(1);

	optval = malloc(sizeof(option_value_t));
	optval->name = strdup(save_name);

	if (is_cmd)
		asprintf(&optval->value, "%c", is_cmd);
	else
		asprintf(&optval->value, "%s", mask);

	list_append(opt[0].opts, optval);

	return opt;
}

static option_entry_t* get_vmc1_file_entries(const char* save_name, const char* mask)
{
	return _getVmc1FileOptions(save_name, mask, CMD_CODE_NULL);
}

// PS2 saves are a folder on the memory card
static option_entry_t* _getVmc2FileOptions(const char* save_dir, const char* mask, uint8_t is_cmd)
{
	int dd, r;
	struct io_dirent dirent;
	option_value_t* optval;
	option_entry_t* opt = _initOptions(1);

	LOG("Loading filenames {%s} from 'VMC:/%s'...", mask, save_dir);

	if ((dd = mcio_mcDopen(save_dir)) >= 0)
	{
		// mcio_mcDread returns 1 per entry, 0 at the end, or a negative error
		while ((r = mcio_mcDread(dd, &dirent)) > 0)
		{
			if (strcmp(dirent.name, ".") != 0 && strcmp(dirent.name, "..") != 0 &&
				!(dirent.stat.mode & sceMcFileAttrSubdir) && wildcard_match_icase(dirent.name, mask))
			{
				LOG("Adding '%s' (%s)", dirent.name, mask);

				optval = malloc(sizeof(option_value_t));
				optval->name = strdup(dirent.name);
				if (is_cmd)
					asprintf(&optval->value, "%c", is_cmd);
				else
					asprintf(&optval->value, "%s", mask);

				list_append(opt[0].opts, optval);
			}
		}

		if (r < 0)
			LOG("Error: can't list 'VMC:/%s' (%d)", save_dir, r);

		mcio_mcDclose(dd);
	}

	if (list_count(opt[0].opts) == 0)
	{
		optval = malloc(sizeof(option_value_t));
		asprintf(&optval->name, CHAR_ICON_WARN " --- %s/%s --- " CHAR_ICON_WARN, save_dir, mask);
		asprintf(&optval->value, "%c", CMD_CODE_NULL);
		list_append(opt[0].opts, optval);
	}

	return opt;
}

static option_entry_t* get_vmc2_file_entries(const char* save_dir, const char* mask)
{
	return _getVmc2FileOptions(save_dir, mask, CMD_CODE_NULL);
}

static void _addVmcHexEditCommand(save_entry_t* save)
{
	code_entry_t* cmd;

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_SIGN, _("Hex Edit save game files"), CMD_CODE_NULL);
	cmd->options_count = 1;
	if (save->type == FILE_TYPE_PS2)
		cmd->options = _getVmc2FileOptions(save->dir_name, "*", CMD_HEX_EDIT_FILE);
	else
		cmd->options = _getVmc1FileOptions(save->dir_name, "*", CMD_HEX_EDIT_FILE);
	list_append(save->codes, cmd);
}

// Whether a code's ":file" target applies to this save. PS1 targets name the
// save itself; PS2 targets are files in the save folder, optionally behind a
// "SAVEDIR\" filter.
static int _vmc_code_matches(const save_entry_t* save, const char* target)
{
	char* dir;
	int ret;

	if (!target || !target[0] || target[0] == '~')
		return 1;

	if (save->type != FILE_TYPE_PS2)
		return wildcard_match_icase(save->dir_name, strrchr(target, '\\') ? strrchr(target, '\\')+1 : target);

	if (!strchr(target, '\\'))
		return 1;

	dir = strdup(target);
	*strchr(dir, '\\') = 0;
	ret = wildcard_match_icase(save->dir_name, dir);
	free(dir);

	return ret;
}

static void _addVmcCheatCodes(save_entry_t* save)
{
	code_entry_t* cmd;
	list_node_t* node;
	char filePath[256];
	char* buffer;

	if ((buffer = readSavePatch(save->title_id, filePath, sizeof(filePath))) == NULL)
		return;

	cmd = _createHeaderCode(_("Cheats"));
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_USER, _("View Raw Patch File"), CMD_VIEW_RAW_PATCH);
	list_append(save->codes, cmd);

	node = list_tail(save->codes);
	LOG("Loading BSD codes '%s'...", filePath);
	apollo_load_code_list(buffer, save->codes, (save->type == FILE_TYPE_PS2) ? &get_vmc2_file_entries : &get_vmc1_file_entries, save->dir_name);
	free(buffer);

	// A patch can cover several saves of a game (e.g. a system file and the
	// slot files): disable the codes that target a different file
	for (node = list_next(node); (cmd = list_get(node)); node = list_next(node))
		if (!_vmc_code_matches(save, cmd->file))
		{
			// [DEFAULT:...] codes load activated: PS1 applies every code to
			// the save itself, so a rejected one must not stay active
			LOG("(%s) Disabled code '%s'", cmd->file, cmd->name);
			cmd->flags |= (APOLLO_CODE_FLAG_ALERT | APOLLO_CODE_FLAG_DISABLED);
			cmd->activated = 0;
		}
}

/*
 * Function:		ReadLocalCodes()
 * File:			saves.c
 * Project:			Apollo PS3
 * Description:		Reads an entire NCL file into an array of code_entry
 * Arguments:
 *	path:			Path to ncl
 *	_count_count:	Pointer to int (set to the number of codes within the ncl)
 * Return:			Returns an array of code_entry, null if failed to load
 */
int ReadCodes(save_entry_t * save)
{
	code_entry_t * code;
	char filePath[256];
	char * buffer = NULL;

	save->codes = list_alloc();

	if (wildcard_match_icase(save->dir_name, "B?EXEC-*E?"))
	{
		code = _createCmdCode(PATCH_NULL, "", CMD_CODE_NULL);
		free(code->name);
		asprintf(&code->name, "----- " CHAR_ICON_WARN "%s" CHAR_ICON_WARN " -----", _("Save linked to MemCard ID"));
		list_append(save->codes, code);
	}

	// first on every save, like on the other Apollo platforms
	code = _createIconCode(PATCH_COMMAND, CHAR_ICON_SIGN, _("Apply Changes"), CMD_RESIGN_SAVE);
	list_append(save->codes, code);

	code = _createIconCode(PATCH_COMMAND, CHAR_ICON_USER, _("View Save Details"), CMD_VIEW_DETAILS);
	list_append(save->codes, code);

	code = _createIconCode(PATCH_COMMAND, CHAR_ICON_WARN, _("Delete Save Game"), CMD_DELETE_SAVE);
	list_append(save->codes, code);

	if (save->flags & SAVE_FLAG_PS1)
		add_ps1_commands(save);
	else
		add_ps2_commands(save);

	_addBackupCommands(save);

	if ((save->flags & (SAVE_FLAG_PS2|SAVE_FLAG_MEMCARD)) == (SAVE_FLAG_PS2|SAVE_FLAG_MEMCARD))
		_addProtectionCommands(save);

	if ((buffer = readSavePatch(save->title_id, filePath, sizeof(filePath))) == NULL)
		goto skip_end;

	code = _createHeaderCode(_("Cheats"));	
	list_append(save->codes, code);

	code = _createIconCode(PATCH_COMMAND, CHAR_ICON_USER, _("View Raw Patch File"), CMD_VIEW_RAW_PATCH);
	list_append(save->codes, code);

	LOG("Loading BSD codes '%s'...", filePath);
	apollo_load_code_list(buffer, save->codes, &get_file_entries, save->path);
	free (buffer);

skip_end:
	LOG("Loaded %ld codes", list_count(save->codes));

	return list_count(save->codes);
}

static void add_vmc1_import_saves(list_t* list, const char* path, const char* folder)
{
	code_entry_t * cmd;
	DIR *d;
	struct dirent *dir;
	char psvPath[256];

	snprintf(psvPath, sizeof(psvPath), "%s%s", path, folder);
	d = opendir(psvPath);

	if (!d)
		return;

	while ((dir = readdir(d)) != NULL)
	{
		if (!endsWith(dir->d_name, ".PSV") && !endsWith(dir->d_name, ".MCS") && !endsWith(dir->d_name, ".PSX") &&
			!endsWith(dir->d_name, ".PS1") && !endsWith(dir->d_name, ".MCB") && !endsWith(dir->d_name, ".PDA"))
			continue;

		// check for PS1 PSV saves
		if (endsWith(dir->d_name, ".PSV"))
		{
			snprintf(psvPath, sizeof(psvPath), "%s%s%s", path, folder, dir->d_name);
			if (read_file(psvPath, (uint8_t*) psvPath, 0x40) < 0 || psvPath[0x3C] != 0x01)
				continue;
		}

		snprintf(psvPath, sizeof(psvPath), CHAR_ICON_COPY "%c %s", CHAR_TAG_PS1, dir->d_name);
		cmd = _createCmdCode(PATCH_COMMAND, psvPath, CMD_IMP_VMC1SAVE);
		asprintf(&cmd->file, "%s%s%s", path, folder, dir->d_name);
		cmd->codes[1] = FILE_TYPE_PS1;
		list_append(list, cmd);

		LOG("[%s] F(%X) name '%s'", cmd->file, cmd->flags, cmd->name+2);
	}

	closedir(d);
}

int ReadVmc1Codes(save_entry_t * save)
{
	code_entry_t * cmd;

	save->codes = list_alloc();

	if (save->type == FILE_TYPE_MENU)
	{
		add_vmc1_import_saves(save->codes, save->path, PS1_SAVES_PATH_USB);
		add_vmc1_import_saves(save->codes, save->path, PS3_SAVES_PATH_USB);
		if (!list_count(save->codes))
		{
			list_free(save->codes);
			save->codes = NULL;
			return 0;
		}

		list_bubbleSort(save->codes, &sortCodeList_Compare);

		return list_count(save->codes);
	}

	// first on every save, like on the other Apollo platforms
	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_SIGN, _("Apply Changes"), CMD_RESIGN_SAVE);
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_USER, _("View Save Details"), CMD_VIEW_DETAILS);
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_WARN, _("Delete Save Game"), CMD_DELETE_SAVE);
	list_append(save->codes, cmd);

	cmd = _createHeaderCode(_("Save Game Backup"));
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save game to .MCS format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Copy .MCS Save to Storage"), CMD_EXP_VMC1SAVE);
	cmd->options[0].id = PS1SAVE_MCS;
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save game to .PSV format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Copy .PSV Save to Storage"), CMD_EXP_VMC1SAVE);
	cmd->options[0].id = PS1SAVE_PSV;
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export save game to .PSX format"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Copy .PSX Save to Storage"), CMD_EXP_VMC1SAVE);
	cmd->options[0].id = PS1SAVE_AR;
	list_append(save->codes, cmd);

	_addVmcHexEditCommand(save);
	_addVmcCheatCodes(save);

	LOG("Loaded %ld codes", list_count(save->codes));

	return list_count(save->codes);
}

static void add_vmc_import_saves(list_t* list, const char* path, const char* folder)
{
	code_entry_t * cmd;
	DIR *d;
	struct dirent *dir;
	char psvPath[256];
	char data[64];
	char title[256];
	int type, toff;

	snprintf(psvPath, sizeof(psvPath), "%s%s", path, folder);
	d = opendir(psvPath);

	if (!d)
		return;

	while ((dir = readdir(d)) != NULL)
	{
		if (dir->d_type != DT_REG)
			continue;

		if (endsWith(dir->d_name, ".PSV"))
		{
			toff = 0x80;
			type = FILE_TYPE_PSV;
		}
		else if (endsWith(dir->d_name, ".PSU"))
		{
			toff = 0x40;
			type = FILE_TYPE_PSU;
		}
		else if (endsWith(dir->d_name, ".MAX"))
		{
			toff = 0x10;
			type = FILE_TYPE_MAX;
		}
		else if (endsWith(dir->d_name, ".CBS"))
		{
			toff = 0x14;
			type = FILE_TYPE_CBS;
		}
		else if (endsWith(dir->d_name, ".XPS") || endsWith(dir->d_name, ".SPS"))
		{
			toff = 0x15;
			type = FILE_TYPE_XPS;
		}
		else continue;

		snprintf(psvPath, sizeof(psvPath), "%s%s%s", path, folder, dir->d_name);
		LOG("Reading %s...", psvPath);

		if (type == FILE_TYPE_PSV && (read_file(psvPath, (uint8_t*) data, 0x40) < 0 || data[0x3C] != 0x02))
			continue;

		FILE *fp = fopen(psvPath, "rb");
		if (!fp) {
			LOG("Unable to open '%s'", psvPath);
			continue;
		}

		fseek(fp, toff, SEEK_SET);
		if (type == FILE_TYPE_XPS)
		{
			// Skip the variable size header
			fread(&toff, 1, sizeof(int), fp);
			fseek(fp, toff, SEEK_CUR);
			fread(&toff, 1, sizeof(int), fp);
			fseek(fp, toff + 10, SEEK_CUR);
		}
		fread(data, 1, sizeof(data), fp);
		fclose(fp);

		snprintf(title, sizeof(title), "%s (%.10s) %s", CHAR_ICON_COPY, data+2, dir->d_name);
		cmd = _createCmdCode(PATCH_COMMAND, title, CMD_IMP_VMC2SAVE);
		cmd->file = strdup(psvPath);
		cmd->codes[1] = type;
		list_append(list, cmd);

		LOG("[%s] F(%X) name '%s'", cmd->file, cmd->flags, cmd->name+2);
	}

	closedir(d);
}

int ReadVmc2Codes(save_entry_t * save)
{
	code_entry_t * cmd;
	char filePath[256];
	char * buffer = NULL;

	save->codes = list_alloc();

	if (save->type == FILE_TYPE_MENU)
	{
		add_vmc_import_saves(save->codes, save->path, PS2_SAVES_PATH_USB);
		add_vmc_import_saves(save->codes, save->path, PS3_SAVES_PATH_USB);

		if (!list_count(save->codes))
		{
			list_free(save->codes);
			save->codes = NULL;
			return 0;
		}
		list_bubbleSort(save->codes, &sortCodeList_Compare);

		return list_count(save->codes);
	}

	// first on every save, like on the other Apollo platforms
	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_SIGN, _("Apply Changes"), CMD_RESIGN_SAVE);
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_USER, _("View Save Details"), CMD_VIEW_DETAILS);
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_WARN, _("Delete Save Game"), CMD_DELETE_SAVE);
	list_append(save->codes, cmd);

	cmd = _createHeaderCode(_("Save Transfer"));
	list_append(save->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy save game to Memory Card"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Copy Save to Memory Card"), CMD_COPY_SAVE_VMC);

//	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy save game to Mass Storage"), CMD_CODE_NULL);
//	cmd->options_count = 1;
//	cmd->options = _createExtOptions(1, _("Copy Save to Mass Storage"), CMD_COPY_SAVE_USB);

	list_append(save->codes, cmd);

	if (save->flags & SAVE_FLAG_PS1)
		add_ps1_commands(save);
	else
		add_ps2_commands(save);

	_addVmcHexEditCommand(save);

	if (save->type == FILE_TYPE_PS2)
		_addProtectionCommands(save);

	_addVmcCheatCodes(save);

	LOG("Loaded %ld codes", list_count(save->codes));

	return list_count(save->codes);
}

// The official online database's lists are cached for a day (ONLINE_CACHE_TIMEOUT)
static int is_official_db(const char* url)
{
	return (strncmp(url, ONLINE_URL, strlen(ONLINE_URL)) == 0);
}

// Downloads url+file to a cache path, unless it's cached and less than a day old
static int _cache_online_file(const char* url, const char* file, const char* path, int show_progress)
{
	struct stat stats;

	if (file_exists(path) == SUCCESS && stat(path, &stats) == 0 && (stats.st_mtime + ONLINE_CACHE_TIMEOUT) >= time(NULL))
		return 1;

	// Keep a stale copy if the download fails (e.g. no network)
	return (http_download(url, file, path, show_progress) || file_exists(path) == SUCCESS);
}

int ReadDatabaseSaves(save_entry_t * game)
{
	code_entry_t* item;
	option_value_t* optval;
	char path[256];

	// FTP backups: the server's current saves.txt (it changes with every upload)
	if (game->flags & SAVE_FLAG_FTP)
	{
		snprintf(path, sizeof(path), APOLLO_LOCAL_CACHE "FTP_%s.txt", game->title_id);
		if (!http_download(game->path, "saves.txt", path, 1))
			return 0;
	}
	// Other online databases (a LAN host, a custom URL): always the current saves.txt
	else if ((game->flags & SAVE_FLAG_ONLINE) && !is_official_db(game->path))
	{
		snprintf(path, sizeof(path), APOLLO_LOCAL_CACHE "URL_%s.txt", game->title_id);
		if (!http_download(game->path, "saves.txt", path, 1))
			return 0;
	}
	// Online database entries: same saves and options, from a cached saves.txt
	else if (game->flags & SAVE_FLAG_ONLINE)
	{
		snprintf(path, sizeof(path), APOLLO_LOCAL_CACHE "%s.txt", game->title_id);
		// show progress: a slow download would otherwise look like a frozen app
		if (!_cache_online_file(game->path, "saves.txt", path, 1))
			return 0;
	}
	else
		snprintf(path, sizeof(path), "%ssaves.txt", game->path);

	char *data = readTextFile(path);
	if (!data)
		return 0;
	
	game->codes = list_alloc();

	for (char *ptr, *line = strtok(data, "\r\n"); line; line = strtok(NULL, "\r\n"))
	{
		if ((ptr = strchr(line, '=')) == NULL)
			continue;

		*ptr++ = 0;
		snprintf(path, sizeof(path), CHAR_ICON_ZIP " %s", ptr);
		item = _createCmdCode(PATCH_COMMAND, path, CMD_CODE_NULL);
		item->file = strdup(line);

		item->options_count = 1;
		item->options = _createMcOptions(1, _("Import to Memory Card"), CMD_DOWNLOAD_MC);

		optval = malloc(sizeof(option_value_t));
		asprintf(&optval->name, "%s (%s)", _("Copy to Storage"), USB_PATH);
		asprintf(&optval->value, "%c%c", CMD_DOWNLOAD_USB, STORAGE_MASS);
		list_append(item->options[0].opts, optval);

		optval = malloc(sizeof(option_value_t));
		asprintf(&optval->name, "%s (%s)", _("Copy to Storage"), HOST_PATH);
		asprintf(&optval->value, "%c%c", CMD_DOWNLOAD_USB, STORAGE_HOST);
		list_append(item->options[0].opts, optval);
		_appendMx4sioOption(item->options[0].opts, _("Copy to Storage"), CMD_DOWNLOAD_USB);
		_appendUdpfsOption(item->options[0].opts, _("Copy to Storage"), CMD_DOWNLOAD_USB);
		list_append(game->codes, item);

		LOG("[%s%s] %s", game->path, item->file, item->name + 1);
	}

	free(data);
	LOG("Loaded %d saves", list_count(game->codes));

	return (list_count(game->codes));
}

list_t * ReadBackupList(const char* userPath)
{
	save_entry_t * item;
	code_entry_t * cmd;
	list_t *list = list_alloc();

	item = _createIconEntry(SAVE_FLAG_ZIP, CHAR_ICON_ZIP, _("Extract Archives (Zip)"));
	item->path = strdup(usb_source_name() ? usb_source_name() : USB_PATH);
	item->type = FILE_TYPE_ZIP;
	list_append(list, item);

	item = _createIconEntry(0, CHAR_ICON_NET, _("Network Tools"));
	item->path = strdup("");
	item->type = FILE_TYPE_NET;
	list_append(list, item);

	return list;
}

int ReadBackupCodes(save_entry_t * bup)
{
	code_entry_t * cmd;
	char tmp[256];

	switch(bup->type)
	{
	case FILE_TYPE_ZIP:
		break;

	case FILE_TYPE_NET:
		bup->codes = list_alloc();
		// asks for the URL with the on-screen keyboard, and saves the file to the root of the storage picked
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_NET, _("URL link Downloader (http, https, ftp, ftps)"), CMD_CODE_NULL);
		cmd->options_count = 1;
		cmd->options = _createExtOptions(1, _("Download to Storage"), CMD_URL_DOWNLOAD);
		list_append(bup->codes, cmd);
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_NET, _("Local Web Server (full system access)"), CMD_NET_WEBSERVER);
		list_append(bup->codes, cmd);
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_NET, _("LAN Save Sharing: Connect to a host"), CMD_NET_LAN_CONNECT);
		list_append(bup->codes, cmd);
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_NET, _("LAN Save Sharing: Start host mode"), CMD_NET_LAN_HOST);
		list_append(bup->codes, cmd);
		return list_count(bup->codes);
/*
	case FILE_TYPE_PRX:
		bup->codes = list_alloc();

		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_USER, _("Install Save-game Key Dumper plugin"), CMD_SETUP_PLUGIN);
		cmd->codes[1] = 1;
		list_append(bup->codes, cmd);
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_LOCK, _("Disable Save-game Key Dumper plugin"), CMD_SETUP_PLUGIN);
		cmd->codes[1] = 0;
		list_append(bup->codes, cmd);

		return list_count(bup->codes);
*/
	default:
		return 0;
	}

	bup->codes = list_alloc();

	LOG("Loading files from '%s'...", bup->path);

	DIR *d;
	struct dirent *dir;
	d = opendir(bup->path);

	if (d)
	{
		while ((dir = readdir(d)) != NULL)
		{
			if (!endsWith(dir->d_name, ".RAR") && !endsWith(dir->d_name, ".ZIP") && !endsWith(dir->d_name, ".7Z"))
				continue;

			snprintf(tmp, sizeof(tmp), CHAR_ICON_ZIP " %s %s%s", _("Extract"), bup->path, dir->d_name);
			cmd = _createCmdCode(PATCH_COMMAND, tmp, CMD_EXTRACT_ARCHIVE);
			asprintf(&cmd->file, "%s%s", bup->path, dir->d_name);

			LOG("[%s] name '%s'", cmd->file, cmd->name +2);
			list_append(bup->codes, cmd);
		}
		closedir(d);
	}

	if (!list_count(bup->codes))
	{
		list_free(bup->codes);
		bup->codes = NULL;
		return 0;
	}

	LOG("%ld items loaded", list_count(bup->codes));

	return list_count(bup->codes);
}

/*
 * Function:		UnloadGameList()
 * File:			saves.c
 * Project:			Apollo PS3
 * Description:		Free entire array of game_entry
 * Arguments:
 *	list:			Array of game_entry to free
 *	count:			number of game entries
 * Return:			void
 */
void UnloadGameList(list_t * list)
{
	list_node_t *node;
	save_entry_t *item;

	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		free(item->name);
		free(item->path);
		free(item->dir_name);
		free(item->title_id);
		free(item->icon);

		apollo_free_code_list(item->codes, list_head(item->codes));
		item->codes = NULL;

		free(item);
	}

	list_free(list);

	LOG("UnloadGameList() :: Successfully unloaded game list");
}

/*
 * strcasecmp() on unsigned bytes: newlib's compares plain chars, which are
 * signed on the EE, so UTF-8 (Japanese titles) sorted before everything,
 * even the menu entries. Byte order keeps icon-prefixed menu entries
 * ("Bulk Save Management") first, then Latin titles, then non-Latin ones
 * (by code point: kana before kanji).
 */
static int compare_names(const char* s1, const char* s2)
{
	const uint8_t *a = (const uint8_t*) s1, *b = (const uint8_t*) s2;
	int c1, c2;

	do
	{
		c1 = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
		c2 = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
		a++, b++;
	} while (c1 && c1 == c2);

	return c1 - c2;
}

int sortCodeList_Compare(const void* a, const void* b)
{
	return compare_names(((code_entry_t*) a)->name, ((code_entry_t*) b)->name);
}

/*
 * Function:		qsortSaveList_Compare()
 * File:			saves.c
 * Project:			Apollo PS3
 * Description:		Compares two game_entry for QuickSort
 * Arguments:
 *	a:				First code
 *	b:				Second code
 * Return:			1 if greater, -1 if less, or 0 if equal
 */
int sortSaveList_Compare(const void* a, const void* b)
{
	return compare_names(((save_entry_t*) a)->name, ((save_entry_t*) b)->name);
}

static int parseTypeFlags(int flags)
{
	if (flags & SAVE_FLAG_PACKED)
		return ((flags & SAVE_FLAG_PS1) ? FILE_TYPE_PSX : FILE_TYPE_PSU);
	else if (flags & SAVE_FLAG_VMC)
		return ((flags & SAVE_FLAG_PS1) ? FILE_TYPE_VMC : FILE_TYPE_VMC+1);
	else if (flags & SAVE_FLAG_PS1)
		return FILE_TYPE_PS1;
	else if (flags & SAVE_FLAG_PS2)
		return FILE_TYPE_PS2;

	return 0;
}

int sortSaveList_Compare_Type(const void* a, const void* b)
{
	int ta = parseTypeFlags(((save_entry_t*) a)->flags);
	int tb = parseTypeFlags(((save_entry_t*) b)->flags);

	if (ta == tb)
		return sortSaveList_Compare(a, b);
	else if (ta < tb)
		return -1;
	else
		return 1;
}

int sortSaveList_Compare_TitleID(const void* a, const void* b)
{
	char* ta = ((save_entry_t*) a)->title_id;
	char* tb = ((save_entry_t*) b)->title_id;

	if (!ta)
		return (-1);

	if (!tb)
		return (1);

	int ret = strcasecmp(ta, tb);

	return (ret ? ret : sortSaveList_Compare(a, b));
}

static void check_ps1_savegame(const char* path, const char* d_name, list_t *list, int flags)
{
	uint64_t size = 0;
	save_entry_t *item;
	char savePath[256];
	char buf[128];

	snprintf(savePath, sizeof(savePath), "%s%s", path, d_name);
	LOG("Checking PS1 save '%s'...", savePath);

	get_file_size(savePath, &size);
	if (!size || size % 0x2000 != 0 || size > 0x20000 ||
		(read_file(savePath, buf, sizeof(buf)) < 0) || buf[0] != 'S' || buf[1] != 'C')
		return;

	char* tmp = sjis2utf8(buf+4);
	item = _createSaveEntry(SAVE_FLAG_PS1 | flags, tmp);
	item->path = strdup(path);
	item->type = FILE_TYPE_PS1;
	item->dir_name = strdup(d_name);
	asprintf(&item->icon, "%c", 0);
	asprintf(&item->title_id, "%.10s", d_name+((strlen(d_name) < 12) ? 0 : 2));
	free(tmp);

	if(strlen(item->title_id) == 10 && (item->title_id[4] == '-' || item->title_id[4] == 'P'))
		memmove(&item->title_id[4], &item->title_id[5], 6);

	LOG("[%s] F(%X) name '%s'", item->title_id, item->flags, item->name);
	list_append(list, item);
}

/*
 * A save's title from its icon.sys, as a new UTF-8 string. nlOffset is where
 * the second line of the title starts, and a Shift-JIS separator goes there.
 * Games don't always store a valid one (No One Lives Forever: 0x800, in a 68
 * byte title), so it's only used when it falls inside the title text. The
 * title field itself isn't always NUL terminated either.
 */
static char* iconsys_title(const mcIcon* icon)
{
	char title[sizeof(icon->title) + 3];
	size_t len = strnlen((const char*) icon->title, sizeof(icon->title));
	size_t nl = icon->nlOffset;

	memcpy(title, icon->title, len);
	title[len] = 0;

	if (nl > 0 && nl < len)
	{
		memmove(&title[nl + 2], &title[nl], len - nl + 1);
		memcpy(&title[nl], "\x81\x50", 2);
	}

	return sjis2utf8(title);
}

static void read_ps2_savegames(const char* userPath, list_t *list, int flags)
{
	DIR *d;
	mcIcon iconsys;
	struct dirent *dir;
	save_entry_t *item;
	char sysPath[256];

	d = opendir(userPath);
	if (!d)
		return;

	while ((dir = readdir(d)) != NULL)
	{
		if (strcmp(dir->d_name, ".") == 0 || strcmp(dir->d_name, "..") == 0)
			continue;

		else if (flags & SAVE_FLAG_PS1CARD)
		{
			check_ps1_savegame(userPath, dir->d_name, list, flags);
			continue;
		}
		// Copy protected folders on a memory card come with no file type at
		// all (the attribute is the IOP's old "link" bit), so readdir() gives
		// DT_UNKNOWN: icon.sys decides
		else if (dir->d_type != DT_DIR &&
			!((flags & SAVE_FLAG_MEMCARD) && dir->d_type == DT_UNKNOWN))
			continue;

		snprintf(sysPath, sizeof(sysPath), "%s%s/icon.sys", userPath, dir->d_name);

		LOG("Reading %s...", sysPath);
		if (read_file(sysPath, (uint8_t*) &iconsys, sizeof(mcIcon)) < 0) {
			LOG("Unable to read from '%s'", sysPath);

			// check PS1 save on PS2 memcard
			snprintf(sysPath, sizeof(sysPath), "%s%s/", userPath, dir->d_name);
			check_ps1_savegame(sysPath, dir->d_name, list, flags);
			continue;
		}

		char* tmp = iconsys_title(&iconsys);
		item = _createSaveEntry(SAVE_FLAG_PS2 | flags, tmp);
		item->type = FILE_TYPE_PS2;
		item->icon = strndup(iconsys.view, sizeof(iconsys.view));
		item->dir_name = strdup(dir->d_name);
		asprintf(&item->title_id, "%.10s", dir->d_name+((strlen(dir->d_name) < 12) ? 0 : 2));
		asprintf(&item->path, "%s%s/", userPath, dir->d_name);
		free(tmp);

		if(strlen(item->title_id) == 10 && (item->title_id[4] == '-' || item->title_id[4] == 'P'))
			memmove(&item->title_id[4], &item->title_id[5], 6);

		if ((flags & SAVE_FLAG_MEMCARD) && get_save_protection(item) > 0)
			item->flags |= SAVE_FLAG_LOCKED;

		LOG("[%s] F(%X) name '%s'", item->title_id, item->flags, item->name);
		list_append(list, item);
	}

	closedir(d);
}

static void read_usb_savegames(const char* userPath, list_t *list)
{
	char path[256];

	snprintf(path, sizeof(path), "%s%s", userPath, PS2_SAVES_PATH_USB);
	read_ps2_savegames(path, list, 0);
}

static int set_psx_import_codes(save_entry_t* item)
{
	code_entry_t* cmd;
	item->codes = list_alloc();

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_USER, _("View Save Details"), CMD_VIEW_DETAILS);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Import to Memory Card"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Import to MemCard"), CMD_IMP_SAVE_MC);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_WARN, _("Delete Save Game"), CMD_DELETE_SAVE);
	list_append(item->codes, cmd);

	return list_count(item->codes);
}

/*
 * A packed save file (.PSX, .MCS, .MAX, .CBS, .PSU, .PSV, .XPS/.SPS), by its
 * extension and header: sets its FILE_TYPE_* and copies the name stored in it
 * (for a PS1 save, its name on the memory card) to `name`. Returns
 * SAVE_FLAG_PS1 or SAVE_FLAG_PS2, or 0 if it isn't a packed save.
 */
int get_packed_save_info(const char* path, int* type, char name[64])
{
	char data[64];
	int toff;
	FILE *fp;

	if (endsWith(path, ".PSX"))
	{
		toff = 0;
		*type = FILE_TYPE_PSX;
	}
	else if (endsWith(path, ".MCS"))
	{
		toff = 0x0A;
		*type = FILE_TYPE_MCS;
	}
	else if (endsWith(path, ".MAX"))
	{
		toff = 0x10;
		*type = FILE_TYPE_MAX;
	}
	else if (endsWith(path, ".CBS"))
	{
		toff = 0x14;
		*type = FILE_TYPE_CBS;
	}
	else if (endsWith(path, ".PSU"))
	{
		toff = 0x40;
		*type = FILE_TYPE_PSU;
	}
	else if (endsWith(path, ".PSV"))
	{
		if (read_file(path, (uint8_t*) data, sizeof(data)) < 0)
			return 0;

		toff = (data[0x3C] == 0x01) ? 0x64 : 0x80;
		*type = FILE_TYPE_PSV;
	}
	else if (endsWith(path, ".XPS") || endsWith(path, ".SPS"))
	{
		toff = 0x15;
		*type = FILE_TYPE_XPS;
	}
	else
		return 0;

	LOG("Reading %s...", path);

	fp = fopen(path, "rb");
	if (!fp) {
		LOG("Unable to open '%s'", path);
		return 0;
	}

	fseek(fp, toff, SEEK_SET);
	if (*type == FILE_TYPE_XPS)
	{
		// Skip the variable size header
		fread(&toff, 1, sizeof(int), fp);
		fseek(fp, toff, SEEK_CUR);
		fread(&toff, 1, sizeof(int), fp);
		fseek(fp, toff + 10, SEEK_CUR);
		toff = 0;
	}
	fread(data, 1, sizeof(data), fp);
	fclose(fp);

	memcpy(name, data, sizeof(data));
	return (*type == FILE_TYPE_PSX || *type == FILE_TYPE_MCS || toff == 0x64) ? SAVE_FLAG_PS1 : SAVE_FLAG_PS2;
}

static void read_psx_savegames(const char* userPath, const char* folder, list_t *list)
{
	DIR *d;
	struct dirent *dir;
	save_entry_t *item;
	char psvPath[256];
	char data[64];
	int type, flags;

	snprintf(psvPath, sizeof(psvPath), "%s%s", userPath, folder);
	d = opendir(psvPath);

	if (!d)
		return;

	while ((dir = readdir(d)) != NULL)
	{
		if (dir->d_type != DT_REG)
			continue;

		snprintf(psvPath, sizeof(psvPath), "%s%s%s", userPath, folder, dir->d_name);
		if ((flags = get_packed_save_info(psvPath, &type, data)) == 0)
			continue;

		item = _createSaveEntry(SAVE_FLAG_PACKED, dir->d_name);
		set_psx_import_codes(item);

		item->flags |= flags;
		item->type = type;
		item->path = strdup(psvPath);
		item->dir_name = strdup(data);
		asprintf(&item->title_id, "%.10s", data+2);

		if(strlen(item->title_id) == 10 && (item->title_id[4] == '-' || item->title_id[4] == 'P'))
			memmove(&item->title_id[4], &item->title_id[5], 6);

		LOG("[%s] F(%X) name '%s'", item->title_id, item->flags, item->name);
		list_append(list, item);
	}

	closedir(d);
}

static void read_vmc_files(const char* userPath, const char* folder, list_t *list)
{
	DIR *d;
	struct dirent *dir;
	save_entry_t *item;
	char psvPath[256];
	uint64_t size;
	uint16_t flag;

	snprintf(psvPath, sizeof(psvPath), "%s%s", userPath, folder);
	d = opendir(psvPath);

	if (!d)
		return;

	while ((dir = readdir(d)) != NULL)
	{
		if (dir->d_type == DT_DIR)
		{
			snprintf(psvPath, sizeof(psvPath), "%s%s/", folder, dir->d_name);
			read_vmc_files(userPath, psvPath, list);
			continue;
		}

		if (dir->d_type != DT_REG || !(endsWith(dir->d_name, ".VMC") || endsWith(dir->d_name, ".VM2") ||
			endsWith(dir->d_name, ".BIN") || endsWith(dir->d_name, ".PS2") || endsWith(dir->d_name, ".CARD") ||
			// PS1 VMCs
			endsWith(dir->d_name, ".MCD") || endsWith(dir->d_name, ".MCR") || endsWith(dir->d_name, ".GME") ||
			endsWith(dir->d_name, ".VM1") || endsWith(dir->d_name, ".VMP") || endsWith(dir->d_name, ".VGS") ||
			endsWith(dir->d_name, ".SRM") || endsWith(dir->d_name, ".MC2")))
			continue;

		snprintf(psvPath, sizeof(psvPath), "%s%s%s", userPath, folder, dir->d_name);
		get_file_size(psvPath, &size);

		LOG("Checking %s...", psvPath);
		switch (size)
		{
		case PS1CARD_SIZE:
		case 0x20040:
		case 0x20080:
		case 0x200A0:
		case 0x20F40:
			flag = SAVE_FLAG_PS1;
			break;

		case 0x800000:
		case 0x840000:
		case 0x1000000:
		case 0x1080000:
		case 0x2000000:
		case 0x2100000:
		case 0x4000000:
		case 0x4200000:
			flag = SAVE_FLAG_PS2;
			break;

		default:
			continue;
		}

		// POPS keeps each game's VMCs in its own folder, always named SLOT0.VMC/SLOT1.VMC:
		// show the game folder too ("POPS/<game>/SLOT0.VMC" -> "<game> - SLOT0.VMC")
		if ((flag & SAVE_FLAG_PS1) && strncmp(folder, IMP_POPS_PATH_USB, strlen(IMP_POPS_PATH_USB)) == 0 && strlen(folder) > strlen(IMP_POPS_PATH_USB))
		{
			char game[256], name[256];
			char* sep;

			snprintf(game, sizeof(game), "%s", folder);
			game[strlen(game) - 1] = 0;		// trailing '/'
			sep = strrchr(game, '/');
			snprintf(name, sizeof(name), "%s - %s", sep ? sep + 1 : game, dir->d_name);
			item = _createSaveEntry(flag | SAVE_FLAG_VMC, name);
		}
		else
			item = _createSaveEntry(flag | SAVE_FLAG_VMC, dir->d_name);

		item->type = FILE_TYPE_VMC;
		item->path = strdup(psvPath);
		item->title_id = strdup("VMC");
		asprintf(&item->dir_name, "%s%s", userPath, folder);

		LOG("[%s] F(%X) name '%s'", item->title_id, item->flags, item->name);
		list_append(list, item);
	}

	closedir(d);
}

/*
 * Function:		ReadUserList()
 * File:			saves.c
 * Project:			Apollo PS3
 * Description:		Reads the entire userlist folder into a game_entry array
 * Arguments:
 *	gmc:			Set as the number of games read
 * Return:			Pointer to array of game_entry, null if failed
 */
list_t * ReadUsbList(const char* userPath)
{
	save_entry_t *item;
	code_entry_t *cmd;
	list_t *list;

	// an empty path is no source: opendir("") would read the current folder
	if (!userPath[0] || dir_exists(userPath) != SUCCESS)
		return NULL;

	list = list_alloc();

	item = _createIconEntry(SAVE_FLAG_PS2, CHAR_ICON_COPY, _("Bulk Save Management"));
	item->type = FILE_TYPE_MENU;
	item->codes = list_alloc();
	item->path = strdup(userPath);
	//bulk management hack
	item->dir_name = malloc(sizeof(void**));
	((void**)item->dir_name)[0] = list;

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy selected Saves to Memory Card"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Copy Saves to MemCard"), CMD_COPY_SAVES_HDD);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy all Saves to Memory Card"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Copy Saves to MemCard"), CMD_COPY_ALL_SAVES_HDD);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_NET, _("Start local Web Server"), CMD_SAVE_WEBSERVER);
	list_append(item->codes, cmd);
	list_append(list, item);

	read_usb_savegames(userPath, list);
	read_vmc_files(userPath, IMP_OPLVMC_PATH_USB, list);
	read_vmc_files(userPath, IMP_PS2VMC_PATH_USB, list);
	read_vmc_files(userPath, IMP_PS1VMC_PATH_USB, list);
	read_vmc_files(userPath, IMP_POPS_PATH_USB, list);
	read_psx_savegames(userPath, PS1_SAVES_PATH_USB, list);
	read_psx_savegames(userPath, PS2_SAVES_PATH_USB, list);
	read_psx_savegames(userPath, PS3_SAVES_PATH_USB, list);

	return list;
}

list_t * ReadUserList(const char* userPath)
{
	int mctype;
	save_entry_t *item;
	code_entry_t *cmd;
	list_t *list;

	// an empty path is no source: opendir("") would read the current folder
	if (!userPath[0] || dir_exists(userPath) != SUCCESS)
		return NULL;

	list = list_alloc();
	mctype = check_memcard_type(userPath);

	item = _createIconEntry((mctype == sceMcTypePS1) ? (SAVE_FLAG_PS1|SAVE_FLAG_PS1CARD) : SAVE_FLAG_PS2, CHAR_ICON_COPY, _("Bulk Save Management"));
	item->type = FILE_TYPE_MENU;
	item->codes = list_alloc();
	item->path = strdup(userPath);
	//bulk management hack
	item->dir_name = malloc(sizeof(void**));
	((void**)item->dir_name)[0] = list;

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy selected Saves to Backup Storage"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Copy Saves to Backup Storage"), CMD_COPY_SAVES_USB);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy all Saves to Backup Storage"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Copy Saves to Backup Storage"), CMD_COPY_ALL_SAVES_USB);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _(".PSU Export selected Saves to Backup Storage"), CMD_CODE_NULL);
	if (mctype == sceMcTypePS1)
		memcpy(cmd->name +3, "MCS", 3);

	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Copy Saves to Backup Storage"), CMD_EXPORT_SAVES);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _(".PSU Export All Saves to Backup Storage"), CMD_CODE_NULL);
	if (mctype == sceMcTypePS1)
		memcpy(cmd->name +3, "MCS", 3);

	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Copy Saves to Backup Storage"), CMD_EXPORT_ALL_SAVES);
	list_append(item->codes, cmd);

	if (apollo_config.ftp_url[0])
	{
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_NET, _("Upload selected Saves to FTP"), CMD_UPLOAD_SAVES);
		list_append(item->codes, cmd);
	}

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_NET, _("Start local Web Server"), CMD_SAVE_WEBSERVER);
	list_append(item->codes, cmd);

	cmd = _createHeaderCode(_("Memory Card Image"));
	list_append(item->codes, cmd);

	if (mctype == sceMcTypePS1)
	{
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_VMC, _("Dump Memory Card to .MCR image"), CMD_CODE_NULL);
		cmd->options_count = 1;
		cmd->options = _createExtOptions(1, _("Save .MCR image to Storage"), CMD_DUMP_MC_PS1);
		list_append(item->codes, cmd);
	}
	else
	{
		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_VMC, _("Dump Memory Card to .PS2 image (ECC)"), CMD_CODE_NULL);
		cmd->options_count = 1;
		cmd->options = _createExtOptions(1, _("Save .PS2 image to Storage"), CMD_DUMP_MC_PS2);
		list_append(item->codes, cmd);

		cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_VMC, _("Dump Memory Card to .VMC image (raw)"), CMD_CODE_NULL);
		cmd->options_count = 1;
		cmd->options = _createExtOptions(1, _("Save .VMC image to Storage"), CMD_DUMP_MC_VMC);
		list_append(item->codes, cmd);
	}
	list_append(list, item);

	read_ps2_savegames(userPath, list, SAVE_FLAG_MEMCARD | (mctype == sceMcTypePS1 ? SAVE_FLAG_PS1CARD : 0));

	return list;
}

/*
 * Function:		ReadOnlineList()
 * File:			saves.c
 * Project:			Apollo PS3
 * Description:		Downloads the entire gamelist file into a game_entry array
 * Arguments:
 *	gmc:			Set as the number of games read
 * Return:			Pointer to array of game_entry, null if failed
 */
static void _ReadSaveDbList(const char* base, const char* filepath, uint16_t flags, list_t *list)
{
	save_entry_t *item;
	char *data = readTextFile(filepath);

	if (!data)
		return;

	for (char *ptr, *line = strtok(data, "\r\n"); line; line = strtok(NULL, "\r\n"))
	{
		if ((ptr = strchr(line, '=')) == NULL)
			continue;

		*ptr++ = 0;
		item = _createSaveEntry(flags, ptr);
		item->title_id = strdup(line);
		asprintf(&item->path, "%s%s/", base, item->title_id);

		LOG("+ [%s] %s", item->title_id, item->name);
		list_append(list, item);
	}

	free(data);
}

static void _ReadOnlineListEx(const char* urlPath, uint16_t flag, list_t *list)
{
	char path[256];
	struct stat stats;

	// Other databases (FTP, a LAN host, a custom URL) get their own file
	int official = is_official_db(urlPath);

	snprintf(path, sizeof(path), APOLLO_LOCAL_CACHE "%04X_games.%s", flag, official ? "txt" : "url");

	// re-download if missing, empty (a download cut short by a reset), or +1 day old.
	// FTP backups change with every upload, and others aren't cached: always re-download.
	if ((flag & SAVE_FLAG_FTP) || !official ||
		stat(path, &stats) != 0 || stats.st_size <= 0 ||
		(stats.st_mtime + ONLINE_CACHE_TIMEOUT) < time(NULL))
	{
		if (!http_download(urlPath, "games.txt", path, 0) ||
			stat(path, &stats) != 0 || stats.st_size <= 0)
		{
			LOG("No game list for %s", urlPath);
			unlink_secure(path);
			return;
		}
	}

	_ReadSaveDbList(urlPath, path, flag | SAVE_FLAG_ONLINE, list);
}

// The save database's platforms, in list order. Filter N (SELECT on the
// Saves Database, online_filter) shows only platform N-1; 0 shows all.
// The filter isn't saved: the app starts with all of them.
int online_filter = 0;

static const struct {
	const char* name;
	const char* folder;
	uint16_t flag;
} db_platforms[] = {
	{ "PS1", "PS1/", SAVE_FLAG_PS1 },
	{ "PS2", "PS2/", SAVE_FLAG_PS2 },
};

// The platform a filter shows, or NULL for all of them
const char * online_filter_name(int filter)
{
	return (filter > 0 && filter < ONLINE_FILTER_COUNT) ? db_platforms[filter - 1].name : NULL;
}

static list_t * _ReadOnlineListFiltered(const char* urlPath, int filter)
{
	char url[256];
	list_t *list = list_alloc();
	uint16_t ftp = (apollo_config.ftp_url[0] && strncmp(urlPath, apollo_config.ftp_url, strlen(apollo_config.ftp_url)) == 0) ? SAVE_FLAG_FTP : 0;

	// PSV / PS2 save-games (Zip folder)
	for (int i = 0; i < ONLINE_FILTER_COUNT - 1; i++)
	{
		if (filter > 0 && filter != i + 1)
			continue;

		snprintf(url, sizeof(url), "%s%s", urlPath, db_platforms[i].folder);
		_ReadOnlineListEx(url, db_platforms[i].flag | ftp, list);
	}

	if (!list_count(list))
	{
		list_free(list);
		return NULL;
	}

	return list;
}

// The FTP server's backups (laid out like the online database): every platform
list_t * ReadOnlineList(const char* urlPath)
{
	return _ReadOnlineListFiltered(urlPath, 0);
}

// The save database (online, or on disc/USB/host), only the filtered platforms
list_t * ReadDatabaseListFiltered(const char* sysPath, int filter)
{
	char base[256];
	char path[256];
	list_t *list;

	// No local database (disc, USB, host): use the online one
	if (strncasecmp(sysPath, "http://", 7) == 0 || strncasecmp(sysPath, "https://", 8) == 0)
		return _ReadOnlineListFiltered(sysPath, filter);

	list = list_alloc();

	// PSV / PS2 save-games (Zip folder)
	for (int i = 0; i < ONLINE_FILTER_COUNT - 1; i++)
	{
		if (filter > 0 && filter != i + 1)
			continue;

		snprintf(base, sizeof(base), "%s%s", sysPath, db_platforms[i].folder);
		snprintf(path, sizeof(path), "%sgames.txt", base);
		_ReadSaveDbList(base, path, db_platforms[i].flag | SAVE_FLAG_OFFLINE, list);
	}

	if (!list_count(list))
	{
		list_free(list);
		return NULL;
	}

	return list;
}

list_t * ReadDatabaseList(const char* sysPath)
{
	list_t *list;

	list = ReadDatabaseListFiltered(sysPath, online_filter);

	// A platform with nothing to show (e.g. a local database with PS2 saves
	// only) would lock the user out of the list, and out of SELECT to change it:
	// show them all
	if (!list && online_filter)
	{
		LOG("No %s saves, showing all platforms", online_filter_name(online_filter));
		online_filter = 0;
		list = ReadDatabaseListFiltered(sysPath, 0);
	}

	return list;
}

list_t * ReadVmc1List(const char* userPath)
{
	char filePath[256];
	save_entry_t *item;
	code_entry_t *cmd;
	list_t *list;
	ps1mcData_t* mcdata;

	if (!openMemoryCard(userPath, 0))
	{
		LOG("Error: no PS1 Memory Card detected! (%s)", userPath);
		return NULL;
	}

	mcdata = getMemoryCardData();
	if (!mcdata)
		return NULL;

	list = list_alloc();

	item = _createIconEntry(SAVE_FLAG_PS1, CHAR_ICON_VMC, _("Memory Card Management"));
	item->type = FILE_TYPE_MENU;
	item->path = strdup(userPath);
	item->title_id = strdup("VMC");
	item->codes = list_alloc();
	//bulk management hack
	item->dir_name = malloc(sizeof(void**));
	((void**)item->dir_name)[0] = list;

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy selected Saves to Memory Card"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Copy Saves to MemCard"), CMD_COPY_SAVES_VMC);
	list_append(item->codes, cmd);
	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy all Saves to Memory Card"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Copy Saves to MemCard"), CMD_COPY_ALL_SAVES_VMC);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export selected Saves to Storage (.PSV)"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export Saves to Storage"), CMD_EXP_SAVES_VMC);
	list_append(item->codes, cmd);
	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export all Saves to Storage (.PSV)"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export Saves to Storage"), CMD_EXP_ALL_SAVES_VMC);
	list_append(item->codes, cmd);

	cmd = _createHeaderCode(_("Virtual Memory Card"));
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export Memory Card to .VM1 format"), CMD_CODE_NULL);
	cmd->file = strdup(strrchr(userPath, '/')+1);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Save .VM1 Memory Card to Storage"), CMD_EXP_PS1_VM1);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export Memory Card to .VMP format"), CMD_CODE_NULL);
	cmd->file = strdup(strrchr(userPath, '/')+1);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Save .VMP Memory Card to Storage"), CMD_EXP_PS1_VMP);
	list_append(item->codes, cmd);
	list_append(list, item);

	item = _createIconEntry(SAVE_FLAG_PS1, CHAR_ICON_COPY, _("Import Saves to Virtual Card"));
	item->dir_name = strdup(userPath);
	item->path = strdup(userPath);
	strchr(item->path, '/')[1] = 0;
	asprintf(&item->title_id, " %s", item->path);
	item->type = FILE_TYPE_MENU;
	list_append(list, item);

	for (int i = 0; i < PS1CARD_MAX_SLOTS; i++)
	{
		if (mcdata[i].saveType != PS1BLOCK_INITIAL)
			continue;

		LOG("Reading '%s'...", mcdata[i].saveName);

		char* tmp = sjis2utf8(mcdata[i].saveTitle);
		item = _createSaveEntry(SAVE_FLAG_PS1 | SAVE_FLAG_VMC, tmp);
		item->type = FILE_TYPE_PS1;
		item->title_id = strdup(mcdata[i].saveProdCode);
		item->dir_name =  strdup(mcdata[i].saveName);
		//hack to keep the save block
		asprintf(&item->icon, "%c", i);
		asprintf(&item->path, "%s\n%s", userPath, mcdata[i].saveName);
		free(tmp);

		if(strlen(item->title_id) == 10 && (item->title_id[4] == '-' || item->title_id[4] == 'P'))
			memmove(&item->title_id[4], &item->title_id[5], 6);

		LOG("[%s] F(%X) name '%s'", item->title_id, item->flags, item->name);
		list_append(list, item);
	}

	return list;
}

list_t * ReadVmc2List(const char* userPath)
{
	char filePath[256];
	save_entry_t *item;
	code_entry_t *cmd;
	list_t *list;
	mcIcon iconsys;
	int r, dd, fd;

	r = mcio_vmcInit(userPath);
	if (r < 0)
	{
		LOG("Error: no PS2 Memory Card detected! (%d)", r);
		return NULL;
	}

	list = list_alloc();

	item = _createIconEntry(SAVE_FLAG_PS2, CHAR_ICON_COPY, _("Bulk Save Management"));
	item->type = FILE_TYPE_MENU;
	item->path = strdup(userPath);
	item->codes = list_alloc();
	//bulk management hack
	item->dir_name = malloc(sizeof(void**));
	((void**)item->dir_name)[0] = list;

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy selected Saves to Memory Card"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Copy Saves to MemCard"), CMD_COPY_SAVES_VMC);
	list_append(item->codes, cmd);
	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Copy all Saves to Memory Card"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Copy Saves to MemCard"), CMD_COPY_ALL_SAVES_VMC);
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export selected Saves to Storage (.PSV)"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export Saves to Storage"), CMD_EXP_SAVES_VMC);
	list_append(item->codes, cmd);
	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_COPY, _("Export all Saves to Storage (.PSV)"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createExtOptions(1, _("Export Saves to Storage"), CMD_EXP_ALL_SAVES_VMC);
	list_append(item->codes, cmd);

	cmd = _createHeaderCode(_("Memory Card Image"));
	list_append(item->codes, cmd);

	cmd = _createIconCode(PATCH_COMMAND, CHAR_ICON_WARN, _("Write image to Memory Card (overwrites the card)"), CMD_CODE_NULL);
	cmd->options_count = 1;
	cmd->options = _createMcOptions(1, _("Write image to MemCard"), CMD_RESTORE_MC);
	list_append(item->codes, cmd);
	list_append(list, item);

	item = _createIconEntry(SAVE_FLAG_PS2, CHAR_ICON_COPY, _("Import Saves to Virtual Card"));
	item->path = strdup(userPath);
	strchr(item->path, '/')[1] = 0;
	asprintf(&item->title_id, " %s", item->path);
	item->type = FILE_TYPE_MENU;
	list_append(list, item);

	dd = mcio_mcDopen("/");
	if (dd >= 0)
	{
		struct io_dirent dirent;

		do {
			r = mcio_mcDread(dd, &dirent);
			if ((r) && (strcmp(dirent.name, ".")) && (strcmp(dirent.name, "..")))
			{
				snprintf(filePath, sizeof(filePath), "%s/icon.sys", dirent.name);
				LOG("Reading %s...", filePath);

				fd = mcio_mcOpen(filePath, sceMcFileAttrReadable | sceMcFileAttrFile);
				if (fd < 0) {
					LOG("Unable to read from '%s'", filePath);
					continue;
				}

				r = mcio_mcRead(fd, &iconsys, sizeof(mcIcon));
				mcio_mcClose(fd);

				if (r != sizeof(mcIcon))
					continue;

				char* tmp = iconsys_title(&iconsys);
				item = _createSaveEntry(SAVE_FLAG_PS2 | SAVE_FLAG_VMC | ((dirent.stat.mode & sceMcFileAttrDupProhibit) ? SAVE_FLAG_LOCKED : 0), tmp);
				item->type = FILE_TYPE_PS2;
				item->icon = strndup(iconsys.view, sizeof(iconsys.view));
				item->dir_name = strdup(dirent.name);
				asprintf(&item->title_id, "%.10s", dirent.name+((strlen(dirent.name) < 12) ? 0 : 2));
				asprintf(&item->path, "%s\n%s/", userPath, dirent.name);
				free(tmp);

				if(strlen(item->title_id) == 10 && (item->title_id[4] == '-' || item->title_id[4] == 'P'))
					memmove(&item->title_id[4], &item->title_id[5], 6);

				LOG("[%s] F(%X) name '%s'", item->title_id, item->flags, item->name);
				list_append(list, item);
			}
		} while (r);

		mcio_mcDclose(dd);
	}

	return list;
}

// A URL to show on screen: "ftp://user:pass@host/" without the user and password
const char* url_to_display(const char* url, char* buf, size_t size)
{
	const char *scheme = strstr(url, "://"), *at;

	if (!scheme || (at = strchr(scheme + 3, '@')) == NULL || (strchr(scheme + 3, '/') && strchr(scheme + 3, '/') < at))
		return url;

	snprintf(buf, size, "%.*s%s", (int)(scheme + 3 - url), url, at + 1);
	return buf;
}

int get_save_details(const save_entry_t* save, char **details)
{
	char url[256];

	// an online database save has no folder or icon: only its game
	if (save->flags & SAVE_FLAG_ONLINE)
	{
		asprintf(details, "%s\n----- %s -----\n"
			"%s: %s\n"
			"%s: %s\n",
			url_to_display(save->path, url, sizeof(url)),
			(save->flags & SAVE_FLAG_PS1) ? _("PS1 Save") : _("PS2 Save"),
			_("Game"), save->name,
			_("Title ID"), save->title_id);

		return 1;
	}

	if (save->flags & SAVE_FLAG_PACKED)
	{
		asprintf(details, "%s\n\n----- %s -----\n"
			"%s: %s\n"
			"%s: %s\n"
			"%s: %s\n",
			save->path,
			(save->flags & SAVE_FLAG_PS1) ? _("Packed PS1 Save") : _("Packed PS2 Save"),
			_("File"), save->name,
			_("Title ID"), save->title_id,
			_("Folder"), save->dir_name);

		return 1;
	}

	if(save->type == FILE_TYPE_VMC)
	{
		asprintf(details, "%s\n----- %s -----\n"
			"%s: %s\n"
			"%s: %s\n",
			save->path,
			_("Virtual Memory Card"),
			_("File"), strrchr(save->path, '/')+1,
			_("Folder"), save->dir_name);

		return 1;
	}

	if(save->flags & SAVE_FLAG_PS1)
	{
		asprintf(details, "%s\n\n----- %s -----\n"
			"%s: %s\n"
			"%s: %s\n"
			"%s: %s\n",
			save->path,
			_("PS1 Save"),
			_("Game"), save->name,
			_("Title ID"), save->title_id,
			_("File"), save->dir_name);

		return 1;
	}

	if (save->flags & SAVE_FLAG_PS2)
	{
		asprintf(details, "%s\n----- %s -----\n"
			"%s: %s\n"
			"%s: %s\n"
			"%s: %s\n"
			"%s: %s\n",
			save->path,
			_("PS2 Save"),
			_("Game"), save->name,
			_("Title ID"), save->title_id,
			_("Folder"), save->dir_name,
			_("Icon"), save->icon);

		return 1;
	}

	asprintf(details, "%s\n----- %s -----\n"
		"%s: %s\n"
		"%s: %s\n"
		"%s: %s\n",
		save->path,
		_("Save"),
		_("Title"), save->name,
		_("Title ID"), save->title_id,
		_("Dir Name"), save->dir_name);

	return 1;
}
