#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <time.h>
#include <polarssl/md5.h>

#include "saves.h"
#include "menu.h"
#include "common.h"
#include "utils.h"
#include "ps1card.h"
#include "mc_image.h"
#include "mx4sio.h"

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

	zip_directory(tmp, entry->path, export_file);

	sprintf(export_file, "%s%08x.txt", exp_path, apollo_config.user_id);
	FILE* f = fopen(export_file, "a");
	if (f)
	{
		fprintf(f, "%08d.zip=[%s] %s\n", fid, entry->title_id, entry->name);
		fclose(f);
	}

	free(export_file);
	free(tmp);

	stop_loading_screen();
	show_message("%s\n%s%08d.zip", _("Zip file successfully saved to:"), exp_path, fid);
}

static void copySave(const save_entry_t* save, int dev)
{
	char* copy_path;
	char exp_path[256];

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
	copy_directory(save->path, save->path, copy_path);

	free(copy_path);

	stop_loading_screen();
	show_message("%s\n%s", _("Files successfully copied to:"), exp_path);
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

/*
static int webReqHandler(dWebRequest_t* req, dWebResponse_t* res, void* list)
{
	list_node_t *node;
	save_entry_t *item;

	// http://ps3-ip:8080/
	if (strcmp(req->resource, "/") == 0)
	{
		uint64_t hash[2];
		md5_context ctx;

		md5_starts(&ctx);
		for (node = list_head(list); (item = list_get(node)); node = list_next(node))
			md5_update(&ctx, (uint8_t*) item->name, strlen(item->name));

		md5_finish(&ctx, (uint8_t*) hash);
		asprintf(&res->data, APOLLO_LOCAL_CACHE "web%016llx%016llx.html", hash[0], hash[1]);

		if (file_exists(res->data) == SUCCESS)
			return 1;

		FILE* f = fopen(res->data, "w");
		if (!f)
			return 0;

		fprintf(f, "<html><head><meta charset=\"UTF-8\"><style>h1, h2 { font-family: arial; } img { display: none; } table { border-collapse: collapse; margin: 25px 0; font-size: 0.9em; font-family: sans-serif; min-width: 400px; box-shadow: 0 0 20px rgba(0, 0, 0, 0.15); } table thead tr { background-color: #009879; color: #ffffff; text-align: left; } table th, td { padding: 12px 15px; } table tbody tr { border-bottom: 1px solid #dddddd; } table tbody tr:nth-of-type(even) { background-color: #f3f3f3; } table tbody tr:last-of-type { border-bottom: 2px solid #009879; }</style>");
		fprintf(f, "<script language=\"javascript\">function show(sid,src){var im=document.getElementById('img'+sid);im.src=src;im.style.display='block';document.getElementById('btn'+sid).style.display='none';}</script>");
		fprintf(f, "<title>Apollo Save Tool</title></head><body><h1>.:: Apollo Save Tool</h1><h2>Index of %s</h2><table><thead><tr><th>Name</th><th>Icon</th><th>Title ID</th><th>Folder</th><th>Location</th></tr></thead><tbody>", selected_entry->path);

		int i = 0;
		for (node = list_head(list); (item = list_get(node)); node = list_next(node), i++)
		{
			if (item->type == FILE_TYPE_MENU || !(item->flags & (SAVE_FLAG_PS1|SAVE_FLAG_PSP)))
				continue;

			fprintf(f, "<tr><td><a href=\"/zip/%08d/%s_%s.zip\">%s</a></td>", i, item->title_id, item->dir_name, item->name);
			fprintf(f, "<td><button type=\"button\" id=\"btn%d\" onclick=\"show(%d,'/icon/%08x/ICON0.PNG", i, i, i);
			fprintf(f, "')\">Show Icon</button><img id=\"img%d\" alt=\"%s\" height=\"80\"></td>", i, item->name);
			fprintf(f, "<td>%s</td>", item->title_id);
			fprintf(f, "<td>%s</td>", item->dir_name);
			fprintf(f, "<td>%.4s</td></tr>", item->path);
		}

		fprintf(f, "</tbody></table></body></html>");
		fclose(f);
		return 1;
	}

	// http://psp-ip:8080/PSP/games.txt
	if (wildcard_match(req->resource, "/PSP/games.txt"))
	{
		asprintf(&res->data, "%s%s", APOLLO_LOCAL_CACHE, "PSP_games.txt");

		FILE* f = fopen(res->data, "w");
		if (!f)
			return 0;

		for (node = list_head(list); (item = list_get(node)); node = list_next(node))
		{
			if (item->type == FILE_TYPE_MENU || !(item->flags & SAVE_FLAG_PSP))
				continue;

			fprintf(f, "%s=%s\n", item->title_id, item->name);
		}

		fclose(f);
		return 1;
	}

	// http://psp-ip:8080/PSP/BLUS12345/saves.txt
	if (wildcard_match(req->resource, "/PSP/\?\?\?\?\?\?\?\?\?/saves.txt"))
	{
		asprintf(&res->data, "%sweb%.9s_saves.txt", APOLLO_LOCAL_CACHE, req->resource + 5);

		FILE* f = fopen(res->data, "w");
		if (!f)
			return 0;

		int i = 0;
		for (node = list_head(list); (item = list_get(node)); node = list_next(node), i++)
		{
			if (item->type == FILE_TYPE_MENU || !(item->flags & SAVE_FLAG_PSP) || strncmp(item->title_id, req->resource + 5, 9))
				continue;

			fprintf(f, "%08d.zip=(%s) %s\n", i, item->dir_name, item->name);
		}

		fclose(f);
		return 1;
	}

	// http://ps3-ip:8080/zip/00000000/CUSA12345_DIR-NAME.zip
	// http://psp-ip:8080/PSP/BLUS12345/00000000.zip
	if (wildcard_match(req->resource, "/zip/\?\?\?\?\?\?\?\?/\?\?\?\?\?\?\?\?\?_*.zip") ||
		wildcard_match(req->resource, "/PSP/\?\?\?\?\?\?\?\?\?/*.zip"))
	{
		char *base, *path;
		int id = 0;

		sscanf(req->resource + (strncmp(req->resource, "/PSP", 4) == 0 ? 15 : 5), "%08d", &id);
		item = list_get_item(list, id);
		asprintf(&res->data, "%s%s_%s.zip", APOLLO_LOCAL_CACHE, item->title_id, item->dir_name);

		base = strdup(item->path);
		path = strdup(item->path);
		*strrchr(base, '/') = 0;
		*strrchr(base, '/') = 0;

		id = zip_directory(base, path, res->data);

		free(base);
		free(path);
		return id;
	}

	// http://psp-ip:8080/PSP/BLUS12345/ICON0.PNG
	if (wildcard_match(req->resource, "/PSP/\?\?\?\?\?\?\?\?\?/ICON0.PNG"))
	{
		for (node = list_head(list); (item = list_get(node)); node = list_next(node))
		{
			if (item->type == FILE_TYPE_MENU || !(item->flags & SAVE_FLAG_PSP) || strncmp(item->title_id, req->resource + 5, 9))
				continue;

			asprintf(&res->data, "%sICON0.PNG", item->path);
			return (file_exists(res->data) == SUCCESS);
		}

		return 0;
	}

	// http://vita-ip:8080/icon/00000000/ICON0.PNG
	if (wildcard_match(req->resource, "/icon/\?\?\?\?\?\?\?\?/ICON0.PNG"))
	{
		int id = 0;

		sscanf(req->resource + 6, "%08x", &id);
		item = list_get_item(list, id);
		asprintf(&res->data, "%sICON0.PNG", item->path);

		return (file_exists(res->data) == SUCCESS);
	}

	return 0;
}
*/
static void enableWebServer(dWebReqHandler_t handler, void* data, int port)
{
/*
	union SceNetApctlInfo ip_info;

	if (!network_up())
		return;

	memset(&ip_info, 0, sizeof(ip_info));
	sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &ip_info);
	LOG("Starting local web server %s:%d ...", ip_info.ip, port);

	if (dbg_webserver_start(port, handler, data))
	{
		show_message("%s http://%s:%d\n%s", _("Web Server on"), ip_info.ip, port, _("Press OK to stop the Server."));
		dbg_webserver_stop();
	}
	else show_message(_("Error starting Web Server!"));
*/
}

static void importSave(const save_entry_t* save, const char* mc_path)
{
	int ret = 0;

	LOG("Importing save game '%s'... {%s}", save->path, mc_path);
	init_progress_bar("Importing save...");

	switch (save->type)
	{
	case FILE_TYPE_CBS:
		ret = importCBS(save->path, mc_path);
		break;

	case FILE_TYPE_MAX:
		ret = importMAX(save->path, mc_path);
		break;

	case FILE_TYPE_XPS:
		ret = importXPS(save->path, mc_path);
		break;

	case FILE_TYPE_PSU:
		ret = importPSU(save->path, mc_path);
		break;

	case FILE_TYPE_PSV:
		if (save->flags & SAVE_FLAG_PS1)
			ret = importPS1psv(save->path, mc_path, save->dir_name);
		else
			ret = importPSV(save->path, mc_path);
		break;

	case FILE_TYPE_MCS:
		ret = importPS1mcs(save->path, mc_path, save->dir_name);
		break;

	case FILE_TYPE_PSX:
		ret = importPS1psx(save->path, mc_path, save->dir_name);
		break;

	default:
		break;
	}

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

		case CMD_SAVE_WEBSERVER:
//			enableWebServer(webReqHandler, ((void**)selected_entry->dir_name)[0], 8080);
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
/*
		case CMD_NET_WEBSERVER:
//			enableWebServer(dbg_simpleWebServerHandler, NULL, 8080);
			code->activated = 0;
			break;
*/
		default:
			break;
	}

	return;
}
