#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>

// ps2ip.h first: it turns on libcglue's socket aliases (ps2ip_getconfig, ...)
#include <ps2ip.h>
#include <arpa/inet.h>
#include <netman.h>
#include <timer.h>
#include <ps2_network_driver.h>
#include <curl/curl.h>

#include "common.h"
#include "saves.h"

#define HTTP_SUCCESS 	1
#define HTTP_FAILED	 	0
#define HTTP_USER_AGENT "Mozilla/5.0 (PLAYSTATION 2; 1.00)"

#define NET_LINK_SECONDS	10
#define NET_DHCP_SECONDS	30	// a router can take a while to answer (and lwIP backs off between tries)
#define NET_RETRY_SECONDS	30	// after a failed connection, don't wait again before this

enum net_state_enum
{
	NET_STATE_DOWN,
	NET_STATE_UP,
	NET_STATE_NO_ADAPTER,	// DEV9/SMAP didn't load: don't retry
};

static int net_state = NET_STATE_DOWN;
static int net_stack = 0;
static time_t net_fail_time = 0;

// Polls check() once per second, for up to seconds
static int _wait_net_state(int (*check)(void), int seconds)
{
	for (int i = 0; check() <= 0; i++)
	{
		if (i >= seconds)
			return 0;

		sleep(1);
	}

	return 1;
}

static int _link_is_up(void)
{
	return (NetManIoctl(NETMAN_NETIF_IOCTL_GET_LINK_STATUS, NULL, 0, NULL, 0) == NETMAN_NETIF_ETH_LINK_STATE_UP);
}

static int _dhcp_is_bound(void)
{
	t_ip_info ip_info;

	// SMAP is registered as the "sm0" device to the TCP/IP stack
	if (ps2ip_getconfig("sm0", &ip_info) < 0 || !ip_info.dhcp_enabled)
		return -1;

	return (ip_info.dhcp_status == DHCP_STATE_BOUND || ip_info.dhcp_status == DHCP_STATE_OFF);
}

/*
 * (Re)starts the DHCP client, once the link is up: a DISCOVER sent while the
 * link is still down is lost, and lwIP then only retries after backing off
 * (1, 2, 4, 8... seconds), which can take longer than the wait.
 */
static int _start_dhcp(void)
{
	t_ip_info ip_info;

	if (ps2ip_getconfig("sm0", &ip_info) < 0)
		return 0;

	if (ip_info.dhcp_enabled)
	{
		ip_info.dhcp_enabled = 0;
		ps2ip_setconfig(&ip_info);
	}

	ip_info.dhcp_enabled = 1;
	return (ps2ip_setconfig(&ip_info) >= 0);
}

/*
 * Loads DEV9, NETMAN and SMAP (ps2_drivers) and starts the EE TCP/IP stack.
 * Only once: a later attempt (cable plugged in, DHCP back) just waits for the
 * link and the lease again. ps2_drivers' configure_eeip_network() isn't used
 * because it starts the stack on every call.
 */
static int _start_network(void)
{
	struct ip4_addr ip, nm, gw;

	if (init_network_driver(true) != EEIP_INIT_STATUS_OK)
	{
		// no network adapter (DEV9/SMAP didn't load)
		net_state = NET_STATE_NO_ADAPTER;
		return 0;
	}

	// TCP/IP runs on the EE (lwIP); the address comes from DHCP
	ip4_addr_set_zero(&ip);
	ip4_addr_set_zero(&nm);
	ip4_addr_set_zero(&gw);
	ps2ipInit(&ip, &nm, &gw);
	net_stack = 1;

	return 1;
}

int network_up(void)
{
	t_ip_info ip_info;
	struct timeval now;
	int ret = HTTP_FAILED, own_screen;

	if (net_state == NET_STATE_UP)
		return HTTP_SUCCESS;

	if (net_state == NET_STATE_NO_ADAPTER)
		return HTTP_FAILED;

	// One failed attempt (no cable, no DHCP) shouldn't make every download wait again
	gettimeofday(&now, NULL);
	if (net_fail_time && now.tv_sec - net_fail_time < NET_RETRY_SECONDS)
		return HTTP_FAILED;

	// Callers may already show a loading screen: only close the one we open
	own_screen = init_loading_screen("Connecting to the network...");

	if (!net_stack && !_start_network())
		LOG("Network adapter not available");

	else if (LOG("Waiting for network link..."), !_wait_net_state(&_link_is_up, NET_LINK_SECONDS))
		LOG("Network link is down");

	else if (!_start_dhcp())
		LOG("Failed to start DHCP");

	else if (LOG("Waiting for DHCP lease..."), !_wait_net_state(&_dhcp_is_bound, NET_DHCP_SECONDS))
		LOG("DHCP failed");

	else
	{
		if (ps2ip_getconfig("sm0", &ip_info) >= 0)
			LOG("Network up: IP %s", inet_ntoa(ip_info.ipaddr));

		net_state = NET_STATE_UP;
		ret = HTTP_SUCCESS;
	}

	if (own_screen)
		stop_loading_screen();

	if (ret != HTTP_SUCCESS)
	{
		gettimeofday(&now, NULL);
		net_fail_time = now.tv_sec;
	}

	return ret;
}

int network_get_ip(char* ip, size_t len)
{
	t_ip_info ip_info;

	if (net_state != NET_STATE_UP || ps2ip_getconfig("sm0", &ip_info) < 0)
		return 0;

	snprintf(ip, len, "%s", inet_ntoa(ip_info.ipaddr));
	return 1;
}

int network_get_netmask(char* mask, size_t len)
{
	t_ip_info ip_info;

	if (net_state != NET_STATE_UP || ps2ip_getconfig("sm0", &ip_info) < 0)
		return 0;

	snprintf(mask, len, "%s", inet_ntoa(ip_info.netmask));
	return 1;
}

int http_init(void)
{
	// The network itself is only brought up when it's first needed
	curl_global_init(CURL_GLOBAL_ALL);

	return HTTP_SUCCESS;
}

/* follow the CURLOPT_XFERINFOFUNCTION callback definition */
static int update_progress(void *p, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
	LOG("DL: %lld / %lld", dlnow, dltotal);
	update_progress_bar(dlnow, dltotal, (const char*) p);

	return 0;
}

/*
 * Downloads are kept in RAM and written to the file once the transfer is over
 *
 * On real hardware, a USB write in the middle of a TLS transfer (curl writes
 * each chunk as it arrives) hangs for good: the download never returns. Small
 * files only worked because their few bytes stayed in the FILE buffer until
 * fclose(). Every file the app downloads (lists, save zips, updates) is under
 * 2 MB; past DL_MEM_LIMIT the data goes to the file as it arrives instead.
 */
#define DL_MEM_LIMIT	(4 * 1024 * 1024)

typedef struct
{
	FILE* fd;
	uint8_t* buf;
	size_t size;
	size_t alloc;
} dl_write_t;

static int flush_download(dl_write_t* w)
{
	if (w->size && fwrite(w->buf, 1, w->size, w->fd) != w->size)
	{
		LOG("Error writing %d bytes to file", (int) w->size);
		return 0;
	}

	w->size = 0;
	return 1;
}

static size_t write_callback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
	dl_write_t* w = userdata;
	size_t len = size * nmemb;

	if (w->size + len > w->alloc)
	{
		size_t alloc = w->alloc ? w->alloc * 2 : 64 * 1024;
		uint8_t* buf;

		while (alloc < w->size + len)
			alloc *= 2;

		// too big for RAM: write what's buffered, then this chunk
		if (alloc > DL_MEM_LIMIT || (buf = realloc(w->buf, alloc)) == NULL)
		{
			if (!flush_download(w))
				return 0;

			return fwrite(ptr, 1, len, w->fd);
		}

		w->buf = buf;
		w->alloc = alloc;
	}

	memcpy(w->buf + w->size, ptr, len);
	w->size += len;
	return len;
}

// Different on every call and every boot: EE timer ticks since power-on, mixed
static unsigned int rand_port_seed(void)
{
	static unsigned int state = 0;
	struct timeval now;

	gettimeofday(&now, NULL);
	state = state * 1103515245u + 12345u + (unsigned int) GetTimerSystemTime() + (unsigned int) now.tv_usec;
	return state >> 8;
}

static int is_network_url(const char* url)
{
	return (strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0 ||
			strncasecmp(url, "ftp://", 6) == 0 || strncasecmp(url, "ftps://", 7) == 0);
}

#ifdef APOLLO_ENABLE_LOGGING
static int curl_debug(CURL* curl, curl_infotype type, char* data, size_t size, void* userp)
{
	static const char prefix[] = { [CURLINFO_TEXT] = '*', [CURLINFO_HEADER_IN] = '<', [CURLINFO_HEADER_OUT] = '>' };

	// not the data, and not the password
	if (type > CURLINFO_HEADER_OUT || (type == CURLINFO_HEADER_OUT && size > 5 && strncmp(data, "PASS ", 5) == 0))
		return 0;

	while (size && (data[size - 1] == '\n' || data[size - 1] == '\r'))
		size--;

	LOG("curl %c %.*s", prefix[type], (int) size, data);
	return 0;
}
#endif

static void set_curl_opts(CURL* curl)
{
	// Set user agent string
	curl_easy_setopt(curl, CURLOPT_USERAGENT, HTTP_USER_AGENT);
	// not sure how to use this when enabled
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
	// not sure how to use this when enabled
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
	// Set SSL VERSION to TLS 1.2
	curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
	// Set timeout for the connection to build
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
	// This lwIP hands out local ports from the same start on every boot: after a
	// reset, a connection reuses the port of one the router/server still holds
	// open, and its SYN goes unanswered. Pick a random port in the dynamic range.
	curl_easy_setopt(curl, CURLOPT_LOCALPORT, 49152L + (long)(rand_port_seed() % 16000));
	curl_easy_setopt(curl, CURLOPT_LOCALPORTRANGE, 100L);
	// Follow redirects (?)
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	// maximum number of redirects allowed
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 20L);
	// Fail the request if the HTTP code returned is equal to or larger than 400
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
	// request using SSL for the FTP transfer if available
	curl_easy_setopt(curl, CURLOPT_USE_SSL, CURLUSESSL_TRY);
	// Give up on a stalled transfer (less than 1 byte/s for 30 seconds)
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);

#ifdef APOLLO_ENABLE_LOGGING
	// the protocol exchange (FTP commands and replies, HTTP headers) in the log
	curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, &curl_debug);
	curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
#endif
}

// An FTP server that offers TLS but fails the handshake: try again without it
static CURLcode curl_perform(CURL* curl)
{
	CURLcode res = curl_easy_perform(curl);

	if (res == CURLE_SSL_CONNECT_ERROR)
	{
		LOG("TLS failed, retrying without it");
		curl_easy_setopt(curl, CURLOPT_USE_SSL, CURLUSESSL_NONE);
		res = curl_easy_perform(curl);
		curl_easy_setopt(curl, CURLOPT_USE_SSL, CURLUSESSL_TRY);
	}

	return res;
}

static int _curl_download(CURL* curl, const char* url, const char* filename, const char* local_dst, int show_progress)
{
	char full_url[1024];
	CURLcode res;
	FILE* fd;

	if (!filename) filename = "";
	snprintf(full_url, sizeof(full_url), "%s%s", url, filename);
	LOG("URL: %s >> %s", full_url, local_dst);

	// A local database (e.g. "cdfs:/APOLLO/SAVES/" on an Apollo disc) is just copied
	if (!is_network_url(full_url))
	{
		if (file_exists(full_url) != SUCCESS)
			return HTTP_FAILED;

		return (copy_file(full_url, local_dst) == SUCCESS);
	}

	if (network_up() != HTTP_SUCCESS)
		return HTTP_FAILED;

	if (!curl)
	{
		LOG("ERROR: CURL INIT");
		return HTTP_FAILED;
	}

	fd = fopen(local_dst, "wb");
	if (!fd) {
		LOG("fopen Error: File path '%s'", local_dst);
		return HTTP_FAILED;
	}

	curl_easy_setopt(curl, CURLOPT_URL, full_url);
	// The function that will be used to write the data
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &write_callback);
	// The download buffer (and the file it goes to)
	dl_write_t dl = { .fd = fd };
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &dl);

	if (show_progress)
	{
		init_progress_bar("Downloading...");
		/* pass the struct pointer into the xferinfo function */
		curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &update_progress);
		curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void*)&full_url[0]);
		curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	}
	else
		curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);

	// Perform the request
	res = curl_perform(curl);

	// the transfer is over: now the data goes to the file
	if (res == CURLE_OK && !flush_download(&dl))
		res = CURLE_WRITE_ERROR;

	free(dl.buf);
	// close file descriptor
	fclose(fd);

	if (show_progress)
		end_progress_bar();

	if(res != CURLE_OK)
	{
		LOG("curl_easy_perform() failed: %s", curl_easy_strerror(res));
		unlink_secure(local_dst);
		return HTTP_FAILED;
	}

	return HTTP_SUCCESS;
}

int http_download(const char* url, const char* filename, const char* local_dst, int show_progress)
{
	int ret;
	CURL* curl = NULL;

	// a local file needs no curl handle
	if (is_network_url(url) && (curl = curl_easy_init()) != NULL)
		set_curl_opts(curl);

	ret = _curl_download(curl, url, filename, local_dst, show_progress);

	if (curl)
		curl_easy_cleanup(curl);

	return ret;
}

// ---------------------------------------------------------------------------
// FTP: one connection for a whole backup (ftp_init() ... ftp_end())
// ---------------------------------------------------------------------------
static CURL* ftp_ctx = NULL;

/*
 * curl closes an upload's data connection as soon as the last byte is written
 * to the socket: lwIP then sends whatever it still holds together with the FIN,
 * and PCSX2's network emulation drops a segment that carries both ("DEV9: TCP:
 * Invalid packet, packet has data"), cutting the end of the file. Give the
 * data a moment to go out on its own first.
 */
#define UPLOAD_CLOSE_DELAY_MS	300

static int ftp_uploading = 0;

// curl keeps the close callback a connection was made with (its data
// connections included): ftp_init() sets it, and it waits only for uploads
static int ftp_close_socket(void *clientp, curl_socket_t sock)
{
	if (ftp_uploading)
	{
		LOG("Closing upload socket %d in %d ms", (int) sock, UPLOAD_CLOSE_DELAY_MS);
		usleep(UPLOAD_CLOSE_DELAY_MS * 1000);
	}

	return close(sock);
}


void ftp_init(void)
{
	if (!ftp_ctx && (ftp_ctx = curl_easy_init()) != NULL)
	{
		set_curl_opts(ftp_ctx);
		curl_easy_setopt(ftp_ctx, CURLOPT_CLOSESOCKETFUNCTION, &ftp_close_socket);
	}
}

void ftp_end(void)
{
	if (ftp_ctx)
		curl_easy_cleanup(ftp_ctx);

	ftp_ctx = NULL;
}

int ftp_download(const char* url, const char* filename, const char* local_dst, int show_progress)
{
	if (!ftp_ctx)
		return HTTP_FAILED;

	curl_easy_setopt(ftp_ctx, CURLOPT_UPLOAD, 0L);
	curl_easy_setopt(ftp_ctx, CURLOPT_APPEND, 0L);

	return _curl_download(ftp_ctx, url, filename, local_dst, show_progress);
}

typedef struct
{
	const uint8_t* data;
	size_t size;
	size_t pos;
} ul_read_t;

static size_t read_callback(char *ptr, size_t size, size_t nmemb, void *userdata)
{
	ul_read_t* r = userdata;
	size_t len = size * nmemb;

	if (len > r->size - r->pos)
		len = r->size - r->pos;

	memcpy(ptr, r->data + r->pos, len);
	r->pos += len;
	return len;
}

static int upload_progress(void *p, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
	LOG("UL: %lld / %lld", ulnow, ultotal);
	update_progress_bar(ulnow, ultotal, (const char*) p);

	return 0;
}

/*
 * Uploads local_file to url+filename, creating the folders it needs. The file
 * is read into memory first: the cache can be on USB, and USB access in the
 * middle of a transfer hangs on real hardware (see the downloads above).
 * append: add to the end of the remote file (the index files) instead of
 * replacing it.
 */
static int _ftp_upload(const char* local_file, const char* url, const char* filename, int show_progress, int append)
{
	char remote_url[1024];
	ul_read_t ul = { 0 };
	uint8_t* data;
	size_t size;
	CURLcode res;

	if (!ftp_ctx || network_up() != HTTP_SUCCESS)
		return HTTP_FAILED;

	if (read_buffer(local_file, &data, &size) != SUCCESS)
	{
		LOG("Couldn't read '%s'", local_file);
		return HTTP_FAILED;
	}

	ul.data = data;
	ul.size = size;
	snprintf(remote_url, sizeof(remote_url), "%s%s", url, filename);
	LOG("Uploading %s (%d bytes) -> %s%s", local_file, (int) size, url, filename);

	curl_easy_setopt(ftp_ctx, CURLOPT_URL, remote_url);
	curl_easy_setopt(ftp_ctx, CURLOPT_UPLOAD, 1L);
	curl_easy_setopt(ftp_ctx, CURLOPT_APPEND, append ? 1L : 0L);
	curl_easy_setopt(ftp_ctx, CURLOPT_FTP_CREATE_MISSING_DIRS, CURLFTP_CREATE_DIR);
	// please ignore the IP in the PASV response (a server behind NAT)
	curl_easy_setopt(ftp_ctx, CURLOPT_FTP_SKIP_PASV_IP, 1L);
	curl_easy_setopt(ftp_ctx, CURLOPT_READFUNCTION, &read_callback);
	curl_easy_setopt(ftp_ctx, CURLOPT_READDATA, &ul);
	curl_easy_setopt(ftp_ctx, CURLOPT_INFILESIZE_LARGE, (curl_off_t) size);

	if (show_progress)
	{
		init_progress_bar("Uploading...");
		curl_easy_setopt(ftp_ctx, CURLOPT_XFERINFOFUNCTION, &upload_progress);
		curl_easy_setopt(ftp_ctx, CURLOPT_XFERINFODATA, (void*) filename);
		curl_easy_setopt(ftp_ctx, CURLOPT_NOPROGRESS, 0L);
	}
	else
		curl_easy_setopt(ftp_ctx, CURLOPT_NOPROGRESS, 1L);

	ftp_uploading = 1;
	res = curl_perform(ftp_ctx);
	ftp_uploading = 0;

	// the handle is reused: back to downloads
	curl_easy_setopt(ftp_ctx, CURLOPT_UPLOAD, 0L);
	curl_easy_setopt(ftp_ctx, CURLOPT_APPEND, 0L);
	curl_easy_setopt(ftp_ctx, CURLOPT_READDATA, NULL);
	free(data);

	if (show_progress)
		end_progress_bar();

	if (res != CURLE_OK)
	{
		LOG("curl_easy_perform() failed: %s", curl_easy_strerror(res));
		return HTTP_FAILED;
	}

	return HTTP_SUCCESS;
}

int ftp_upload(const char* local_file, const char* url, const char* filename, int show_progress)
{
	return _ftp_upload(local_file, url, filename, show_progress, 0);
}

int ftp_append(const char* local_file, const char* url, const char* filename)
{
	return _ftp_upload(local_file, url, filename, 0, 1);
}

void http_end(void)
{
	curl_global_cleanup();

	if (net_stack)
	{
		ps2ipDeinit();
		NetManDeinit();
	}
}
