/*
*   LAN save sharing: host and client
*
*   Host: serves this system's saves to other Apollo apps on the LAN, in the
*   Online DB layout they already read:
*
*     /db/<PLAT>/games.txt              TITLEID=Game name
*     /db/<PLAT>/<TITLEID>/saves.txt    <n>.zip=[folder] Save name
*     /db/<PLAT>/<TITLEID>/<n>.zip      the save as a zipped .PSV, made on request
*     /db/<PLAT>/<TITLEID>/icon0.png    the title's icon
*
*   PLAT is PS2 or PS1, the same format as the official Online DB. The saves
*   offered are the ones the FTP backup can upload: those on the Memory Cards,
*   in the virtual memory cards on USB, PS1 saves on USB, and .PSV files on USB.
*   Each download is exported, zipped and sent from memory (the cache may be
*   in RAM); libmc and the virtual cards are used by one request at a time.
*
*   The host also answers LAN discovery probes (UDP port 8099) while it runs.
*   The PS2 has no system name: its replies carry none, and clients show its IP.
*
*   Client: finds the hosts on the LAN, and points the save database menu at
*   the one the user picks (lan_db_url) until they leave it.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <pthread.h>
#include <mini18n.h>
#include <dbglogger.h>
#include <dbglogger_web.h>

#include "saves.h"
#include "common.h"
#include "settings.h"
#include "ps1card.h"
#include "mcio.h"
#include <lan_discovery.h>
#include "lan_host.h"

#define LAN_HOST_ZIP        APOLLO_LOCAL_CACHE "lanhost.zip"

// Apollo's discovery protocol (dbglogger's lan_discovery.h), set before every
// use: UDP port 8099 (not 987: the PS4 system uses it for Remote Play discovery)
#define APOLLO_DISCOVER_PORT    8099
#define APOLLO_DISCOVER_PROBE   "APOLLO? 1 "
#define APOLLO_DISCOVER_REPLY   "APOLLO! 1 "

static void apollo_discover_setup(void)
{
	lan_disc_setup(APOLLO_DISCOVER_PORT, APOLLO_DISCOVER_PROBE, APOLLO_DISCOVER_REPLY);
}

enum { HOST_PS2, HOST_PS1, HOST_PLAT_COUNT };

static const char* plat_names[HOST_PLAT_COUNT] = { "PS2", "PS1" };

// How a save is exported
enum {
	SRC_MEMCARD,    // PS2 save folder on a Memory Card: exportPSV()
	SRC_PS1,        // PS1 save file (Memory Card or USB): exportPS1psv()
	SRC_VMC2,       // save in a PS2 virtual memory card: vmc_export_psv()
	SRC_VMC1,       // save in a PS1 virtual memory card: saveSingleSave()
	SRC_PSV,        // a .PSV file on USB: zipped as it is
};

typedef struct
{
	int plat;           // HOST_PS2, HOST_PS1
	int src;            // SRC_*
	char key[24];       // title ID, safe for a URL path
	char* name;         // save name
	char* dir_name;     // save folder (PS2), file name (PS1)
	char* path;         // save folder, card image, or .PSV file
	char* where;        // "mc0", "mass", or the card's file name
	int slot;           // PS1 virtual card slot
	char* icon;         // PS2 saves: the icon file in the save folder
} host_save_t;

static struct
{
	host_save_t* saves;
	int count, alloc;
	int per_plat[HOST_PLAT_COUNT];

	pthread_mutex_t lock;

	volatile int disc_run;
	pthread_t disc_tid;
	char disc_info[LAN_DISC_INFO_LEN];
} host;

char lan_db_url[256];
int lan_connect_request;

/* --- index --------------------------------------------------------------- */

static void make_key(char* out, size_t len, const char* title_id)
{
	size_t i = 0;

	if (!title_id || !title_id[0])
		title_id = "UNKNOWN";

	for (; *title_id && i + 1 < len; title_id++)
		out[i++] = (isalnum((uint8_t)*title_id) || *title_id == '-' || *title_id == '_') ? *title_id : '_';
	out[i] = 0;
}

static void add_save(int plat, int src, const save_entry_t* item, const char* path, const char* where, int slot)
{
	host_save_t* s;

	if (host.count == host.alloc)
	{
		int n = host.alloc ? host.alloc * 2 : 64;
		host_save_t* p = realloc(host.saves, n * sizeof(host_save_t));

		if (!p)
			return;
		host.saves = p;
		host.alloc = n;
	}

	s = &host.saves[host.count++];
	memset(s, 0, sizeof(*s));
	s->plat = plat;
	s->src = src;
	make_key(s->key, sizeof(s->key), item->title_id);
	s->name = strdup(item->name ? item->name : "");
	s->dir_name = strdup(item->dir_name ? item->dir_name : "");
	s->path = strdup(path ? path : "");
	s->where = strdup(where);
	s->slot = slot;
	if (plat == HOST_PS2 && item->icon && item->icon[0])
		s->icon = strdup(item->icon);
	host.per_plat[plat]++;
}

// Where a card's saves come from: "<where>: <folder>/<card file>". The file
// name alone repeats (SCEVMC0.VME in every PS2 Classics save, POPS's SLOT0.VMC).
static void card_label(char* out, size_t len, const char* where, const char* path)
{
	const char *file = strrchr(path, '/'), *dir = file;

	if (!file)
	{
		snprintf(out, len, "%s: %s", where, path);
		return;
	}

	while (dir > path && dir[-1] != '/')
		dir--;

	snprintf(out, len, "%s: %s", where, (dir > path) ? dir : file + 1);
}

// Adds the saves inside a virtual memory card image
static void index_card(const save_entry_t* card, const char* where)
{
	char label[128];
	int ps1 = (card->flags & SAVE_FLAG_PS1) != 0;
	list_t* list;
	list_node_t* node;
	save_entry_t* item;

	LOG("[LAN host] reading %s card %s", ps1 ? "PS1" : "PS2", card->path);
	list = ps1 ? ReadVmc1List(card->path) : ReadVmc2List(card->path);
	card_label(label, sizeof(label), where, card->path);
	if (list)
	{
		for (node = list_head(list); (item = list_get(node)); node = list_next(node))
		{
			if (ps1 && item->type == FILE_TYPE_PS1 && item->icon)
				add_save(HOST_PS1, SRC_VMC1, item, card->path, label, (uint8_t) item->icon[0]);
			else if (!ps1 && item->type == FILE_TYPE_PS2)
				add_save(HOST_PS2, SRC_VMC2, item, card->path, label, 0);
		}

		UnloadGameList(list);
	}

	if (!ps1)
		mcio_vmcFinish();
}

// Adds a save list (a Memory Card's or USB's)
static void index_list(list_t* list, const char* where)
{
	list_node_t* node;
	save_entry_t* item;

	if (!list)
		return;

	for (node = list_head(list); (item = list_get(node)); node = list_next(node))
	{
		switch (item->type)
		{
		case FILE_TYPE_PS2:
			// a save folder on USB isn't offered: its files can come back broken
			if (item->flags & SAVE_FLAG_MEMCARD)
				add_save(HOST_PS2, SRC_MEMCARD, item, item->path, where, 0);
			break;

		case FILE_TYPE_PS1:
			add_save(HOST_PS1, SRC_PS1, item, item->path, where, 0);
			break;

		case FILE_TYPE_PSV:
			if (item->flags & (SAVE_FLAG_PS1 | SAVE_FLAG_PS2))
				add_save((item->flags & SAVE_FLAG_PS1) ? HOST_PS1 : HOST_PS2, SRC_PSV, item, item->path, where, 0);
			break;

		case FILE_TYPE_VMC:
			if (item->flags & SAVE_FLAG_VMC)
				index_card(item, where);
			break;

		default:
			break;
		}
	}

	UnloadGameList(list);
}

static void free_index(void)
{
	for (int i = 0; i < host.count; i++)
	{
		free(host.saves[i].name);
		free(host.saves[i].dir_name);
		free(host.saves[i].path);
		free(host.saves[i].where);
		free(host.saves[i].icon);
	}

	free(host.saves);
	host.saves = NULL;
	host.count = host.alloc = 0;
	memset(host.per_plat, 0, sizeof(host.per_plat));
}

static void build_index(void)
{
	free_index();

	if (dir_exists(MC0_PATH) == SUCCESS)
		index_list(ReadUserList(MC0_PATH), "mc0");

	if (dir_exists(MC1_PATH) == SUCCESS)
		index_list(ReadUserList(MC1_PATH), "mc1");

	if (dir_exists(USB_PATH) == SUCCESS)
		index_list(ReadUsbList(USB_PATH), "mass");

	LOG("[LAN host] %d saves: PS2 %d, PS1 %d", host.count, host.per_plat[HOST_PS2], host.per_plat[HOST_PS1]);
}

/* --- exports ------------------------------------------------------------- */

// Exports save `s` as a .PSV in the cache; psv gets its path
static int export_psv(const host_save_t* s, char* psv)
{
	get_psv_filename(psv, APOLLO_LOCAL_CACHE, s->dir_name);
	unlink_secure(psv);

	switch (s->src)
	{
	case SRC_MEMCARD:
		return exportPSV(s->path, APOLLO_LOCAL_CACHE);

	case SRC_PS1:
		return exportPS1psv(s->path, s->dir_name, psv);

	case SRC_VMC2:
	{
		int ok = (mcio_vmcInit(s->path) >= 0) && vmc_export_psv(s->dir_name, APOLLO_LOCAL_CACHE);

		mcio_vmcFinish();
		return ok;
	}

	case SRC_VMC1:
		return openMemoryCard(s->path, 0) && saveSingleSave(APOLLO_LOCAL_CACHE, s->slot, PS1SAVE_PSV);
	}

	return 0;
}

// The save as a zipped .PSV, in a malloc'd buffer
static uint8_t* export_save(const host_save_t* s, size_t* size)
{
	char psv[256];
	uint8_t* data = NULL;
	int ok;

	pthread_mutex_lock(&host.lock);
	unlink_secure(LAN_HOST_ZIP);

	if (s->src == SRC_PSV)
		ok = zip_file(s->path, LAN_HOST_ZIP);
	else
	{
		ok = export_psv(s, psv) && zip_file(psv, LAN_HOST_ZIP);
		unlink_secure(psv);
	}

	if (!ok || read_buffer(LAN_HOST_ZIP, &data, size) != SUCCESS)
		data = NULL;

	unlink_secure(LAN_HOST_ZIP);
	pthread_mutex_unlock(&host.lock);

	if (!data)
		LOG("[LAN host] error zipping %s save '%s'", plat_names[s->plat], s->dir_name);

	return data;
}

// A save's icon as a malloc'd PNG, rendered as the save list does, or NULL
static uint8_t* export_icon(const host_save_t* s, size_t* size)
{
	save_entry_t e;
	char slot[2] = { (char) s->slot, 0 };
	uint8_t* png = NULL;
	int ok = 1;

	if (s->src == SRC_PSV || (s->plat == HOST_PS2 && !s->icon))
		return NULL;

	memset(&e, 0, sizeof(e));
	e.type = (s->plat == HOST_PS1) ? FILE_TYPE_PS1 : FILE_TYPE_PS2;
	e.path = s->path;
	e.dir_name = s->dir_name;
	e.icon = (s->src == SRC_VMC1) ? slot : s->icon;
	if (s->src == SRC_VMC1 || s->src == SRC_VMC2)
		e.flags = SAVE_FLAG_VMC;

	pthread_mutex_lock(&host.lock);

	if (s->src == SRC_VMC2)
		ok = (mcio_vmcInit(s->path) >= 0);
	else if (s->src == SRC_VMC1)
		ok = openMemoryCard(s->path, 0);

	if (ok)
		png = save_icon_png(&e, NULL, size);

	if (s->src == SRC_VMC2)
		mcio_vmcFinish();

	pthread_mutex_unlock(&host.lock);
	return png;
}

/* --- web ----------------------------------------------------------------- */

static int text_reply(web_response_t* out, char* buf, size_t len, const char* type)
{
	if (!buf)
		buf = strdup("");
	if (!buf)
		return 0;

	out->data = buf;
	out->size = len;
	strncpy(out->type, type, sizeof(out->type) - 1);
	return 1;
}

static int find_plat(const char* name, size_t len)
{
	for (int i = 0; i < HOST_PLAT_COUNT; i++)
		if (strlen(plat_names[i]) == len && strncmp(plat_names[i], name, len) == 0)
			return i;

	return -1;
}

// "/db/" page: what's shared, for a web browser
static int index_page(web_response_t* out)
{
	char* buf = NULL;
	size_t len = 0;

	web_printf(&buf, &len, "<html><head><meta charset=\"UTF-8\"><title>Apollo LAN host</title></head>"
		"<body style=\"font-family: sans-serif\"><h1>Apollo Save Tool - PlayStation 2</h1>"
		"<p>Set another Apollo app's Online DB URL to this page's address to browse these saves.</p><ul>");

	for (int p = 0; p < HOST_PLAT_COUNT; p++)
		web_printf(&buf, &len, "<li><a href=\"/db/%s/games.txt\">%s</a>: %d saves</li>", plat_names[p], plat_names[p], host.per_plat[p]);

	web_printf(&buf, &len, "</ul></body></html>");
	return text_reply(out, buf, len, ".html");
}

static int games_txt(int plat, web_response_t* out)
{
	char* buf = NULL;
	size_t len = 0;

	for (int i = 0; i < host.count; i++)
	{
		int seen = 0;

		if (host.saves[i].plat != plat)
			continue;

		// one line per title, named after its first save
		for (int j = 0; j < i && !seen; j++)
			seen = (host.saves[j].plat == plat && strcmp(host.saves[j].key, host.saves[i].key) == 0);

		if (!seen)
			web_printf(&buf, &len, "%s=%s\r\n", host.saves[i].key, host.saves[i].name);
	}

	return text_reply(out, buf, len, ".txt");
}

static int saves_txt(int plat, const char* key, web_response_t* out)
{
	char* buf = NULL;
	size_t len = 0;

	for (int i = 0; i < host.count; i++)
	{
		const host_save_t* s = &host.saves[i];

		if (s->plat == plat && strcmp(s->key, key) == 0)
			web_printf(&buf, &len, "%d.zip=[%s] %s (%s)\r\n", i, s->dir_name, s->name, s->where);
	}

	return buf ? text_reply(out, buf, len, ".txt") : 0;
}

static int lan_host_handler(web_request_t* req, web_response_t* out, void* usr_data)
{
	const char *res = req->resource, *p, *q;
	char key[24], file[32];
	int plat;

	(void) usr_data;

	if (strcmp(res, "/") == 0 || strcmp(res, "/db") == 0 || strcmp(res, "/db/") == 0)
		return index_page(out);

	if (strncmp(res, "/db/", 4) != 0)
		return 0;

	// /db/<PLAT>/...
	p = res + 4;
	if ((q = strchr(p, '/')) == NULL || (plat = find_plat(p, q - p)) < 0)
		return 0;

	p = q + 1;
	if (strcmp(p, "games.txt") == 0)
		return games_txt(plat, out);

	// <TITLEID>/<file>
	if ((q = strchr(p, '/')) == NULL || (size_t)(q - p) >= sizeof(key) || strchr(q + 1, '/'))
		return 0;

	snprintf(key, sizeof(key), "%.*s", (int)(q - p), p);
	snprintf(file, sizeof(file), "%s", q + 1);

	if (strcmp(file, "saves.txt") == 0)
		return saves_txt(plat, key, out);

	// the title's icon, from its first save that has one
	if (strcasecmp(file, "icon0.png") == 0)
	{
		for (int i = 0; i < host.count; i++)
		{
			size_t size;
			uint8_t* png;

			if (host.saves[i].plat != plat || strcmp(host.saves[i].key, key) != 0)
				continue;

			if ((png = export_icon(&host.saves[i], &size)) != NULL)
				return text_reply(out, (char*) png, size, ".png");
		}

		return 0;
	}

	// <n>.zip
	{
		char* end;
		long n = strtol(file, &end, 10);
		size_t size;
		uint8_t* data;

		if (end == file || strcmp(end, ".zip") != 0 || n < 0 || n >= host.count ||
			host.saves[n].plat != plat || strcmp(host.saves[n].key, key) != 0)
			return 0;

		LOG("[LAN host] sending %s save '%s'", plat_names[plat], host.saves[n].dir_name);
		if ((data = export_save(&host.saves[n], &size)) == NULL)
			return 0;

		return text_reply(out, (char*) data, size, ".zip");
	}
}

/* --- discovery ----------------------------------------------------------- */

static void* discovery_thread(void* arg)
{
	int fd = lan_disc_responder_open();

	(void) arg;
	if (fd < 0)
	{
		LOG("[LAN host] discovery: can't bind UDP port %d", lan_disc_port());
		return NULL;
	}

	LOG("[LAN host] discovery: answering on UDP port %d", lan_disc_port());
	while (host.disc_run)
		if (lan_disc_responder_poll(fd, host.disc_info, 250) > 0)
			LOG("[LAN host] discovery: answered a probe");

	lan_disc_responder_close(fd);
	return NULL;
}

// What discovery replies say about this host. name= goes last (it may have
// spaces), and only when there is one.
static void make_disc_info(const char* sys_name)
{
	char offers[16] = "";
	size_t n;

	for (int p = 0; p < HOST_PLAT_COUNT; p++)
	{
		if (!host.per_plat[p])
			continue;
		if (offers[0])
			strcat(offers, ",");
		strcat(offers, plat_names[p]);
	}

	n = snprintf(host.disc_info, sizeof(host.disc_info), "plat=PS2 port=%d db=/db/ app=" APOLLO_VERSION " offers=%s",
		LAN_HOST_PORT, offers[0] ? offers : "-");

	if (sys_name && sys_name[0] && n < sizeof(host.disc_info))
		snprintf(host.disc_info + n, sizeof(host.disc_info) - n, " name=%s", sys_name);
}

/* --- host start / stop --------------------------------------------------- */

int lan_host_start(const char* sys_name)
{
	build_index();

	pthread_mutex_init(&host.lock, NULL);

	if (!web_server_start(LAN_HOST_PORT, lan_host_handler, NULL))
	{
		pthread_mutex_destroy(&host.lock);
		free_index();
		return 0;
	}

	make_disc_info(sys_name);
	apollo_discover_setup();
	host.disc_run = 1;
	if (pthread_create(&host.disc_tid, NULL, discovery_thread, NULL) != 0)
	{
		LOG("[LAN host] discovery thread not started: manual IP only");
		host.disc_run = 0;
	}

	return 1;
}

void lan_host_stop(void)
{
	if (host.disc_run)
	{
		host.disc_run = 0;
		pthread_join(host.disc_tid, NULL);
	}

	web_server_stop();
	pthread_mutex_destroy(&host.lock);
	free_index();
}

int lan_host_count(int* ps2, int* ps1)
{
	if (ps2) *ps2 = host.per_plat[HOST_PS2];
	if (ps1) *ps1 = host.per_plat[HOST_PS1];

	return host.count;
}

/* --- client -------------------------------------------------------------- */

int lan_find_hosts(const char* sys_name, lan_disc_host_t* hosts, int max_hosts)
{
	char ip[16] = "", mask[16] = "", info[LAN_DISC_INFO_LEN];
	size_t n;

	if (!network_up() || !network_get_ip(ip, sizeof(ip)))
		return -1;
	network_get_netmask(mask, sizeof(mask));

	n = snprintf(info, sizeof(info), "plat=PS2 app=" APOLLO_VERSION " wants=PS2,PS1");
	if (sys_name && sys_name[0] && n < sizeof(info))
		snprintf(info + n, sizeof(info) - n, " name=%s", sys_name);

	LOG("[LAN client] searching from %s/%s", ip, mask);
	apollo_discover_setup();
	return lan_disc_search(info, ip, mask[0] ? mask : NULL, 3000, 1000, hosts, max_hosts);
}

int lan_host_url(const lan_disc_host_t* h, char* url, size_t len)
{
	char port[8] = "8080", db[64] = "/db/";

	lan_disc_get_field(h->info, "port", port, sizeof(port));
	lan_disc_get_field(h->info, "db", db, sizeof(db));

	return snprintf(url, len, "http://%s:%s%s%s", h->ip, port, (db[0] == '/') ? "" : "/", db) < (int) len;
}

int lan_local_ip(char* ip, size_t len)
{
	return network_get_ip(ip, len);
}

int lan_host_url_ip(const char* ip, char* url, size_t len)
{
	unsigned int a, b, c, d;
	char extra;

	// four numbers, nothing after them but spaces
	if (sscanf(ip, "%u.%u.%u.%u %c", &a, &b, &c, &d, &extra) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
		return 0;

	return snprintf(url, len, "http://%u.%u.%u.%u:%d/db/", a, b, c, d, LAN_HOST_PORT) < (int) len;
}
