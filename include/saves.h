#include <pthread.h>
#include <apollo.h>
#include <dbglogger.h>
#include <mini18n.h>
#include "sjis.h"
#define LOG dbglogger_log

#define APOLLO_PATH				"APOLLO/"
#ifdef APOLLO_ENABLE_LOGGING
#define APOLLO_APP_PATH			"host:/APOLLO/"
#else
#define APOLLO_APP_PATH			"mass:/APOLLO/"
#endif
#define APOLLO_USER_PATH		USB_PATH "PS2/EXPORT/"
#define APOLLO_DATA_PATH		APOLLO_APP_PATH "DATA/"
#define APOLLO_LOCAL_CACHE		APOLLO_APP_PATH "CACHE/"
#define APOLLO_UPDATE_URL		"https://api.github.com/repos/bucanero/apollo-ps2/releases/latest"

#define MAX_USB_DEVICES         5
#define MC0_PATH                "mc0:/"
#define MC1_PATH                "mc1:/"
#define USB_PATH                "mass:/"
#define HOST_PATH               "host:/"
#define DISC_PATH               "cdfs:/"
#define DISC_PATCH_PATH         DISC_PATH APOLLO_PATH "PATCHES/"  // .savepatch files on an Apollo disc

#define PS1_SAVES_PATH_USB      "PS1/SAVEDATA/"
#define PS2_SAVES_PATH_USB      "PS2/SAVEDATA/"
#define PS3_SAVES_PATH_USB      "PS3/EXPORT/PSV/"

#define PS1_SAVES_PATH_HDD      APOLLO_PATH "PS1/"
#define PSP_SAVES_PATH_HDD      USB_PATH USER_PATH_USB

#define EXPORT_PATH             "APOLLO/EXPORT/"

#define IMP_PS1VMC_PATH_USB     "PS1/VMC/"
#define IMP_POPS_PATH_USB       "POPS/"
#define IMP_PS2VMC_PATH_USB     "PS2/VMC/"
#define IMP_OPLVMC_PATH_USB     "VMC/"

#define ONLINE_URL              "https://bucanero.github.io/apollo-saves/"
#define ONLINE_PATCH_URL        "https://bucanero.github.io/apollo-patches/PS2/"
#define ONLINE_CACHE_TIMEOUT    24*3600     // 1-day local cache
#define ONLINE_FILTER_COUNT     3           // Online DB filters (SELECT): all, PS1, PS2

// FTP backups: <ftp_url>FTP_USER_FOLDER{PS1,PS2}/, laid out like the online
// database. Other platforms use their account ID here; a PS2 has none.
#define FTP_USER_ID             "0000000000000000"
#define FTP_USER_FOLDER         FTP_USER_ID "/"

enum storage_enum
{
    STORAGE_MC0,
    STORAGE_MC1,
    STORAGE_MASS,
    STORAGE_HOST,
    STORAGE_MX4SIO,
    STORAGE_UDPFS,
};

enum save_sort_enum
{
    SORT_DISABLED,
    SORT_BY_NAME,
    SORT_BY_TITLE_ID,
    SORT_BY_TYPE,
};

enum cmd_code_enum
{
    CMD_CODE_NULL,

// Save commands
    CMD_RESIGN_SAVE,
    CMD_DOWNLOAD_USB,
    CMD_DOWNLOAD_MC,
    CMD_COPY_SAVE_USB,
    CMD_COPY_SAVE_HDD,
    CMD_COPY_SAVE_VMC,
    CMD_EXPORT_ZIP_USB,
    CMD_VIEW_DETAILS,
    CMD_VIEW_RAW_PATCH,
    CMD_RESIGN_VMP,
    CMD_CONVERT_TO_PSV,
    CMD_HEX_EDIT_FILE,
    CMD_EXPORT_DATA_FILE,
    CMD_IMPORT_DATA_FILE,
    CMD_DELETE_SAVE,
    CMD_UPLOAD_SAVE,

// Bulk commands
    CMD_EXPORT_SAVES,
    CMD_EXPORT_ALL_SAVES,
    CMD_EXP_SAVES_VMC,
    CMD_EXP_ALL_SAVES_VMC,
    CMD_COPY_SAVES_USB,
    CMD_COPY_ALL_SAVES_USB,
    CMD_COPY_SAVES_HDD,
    CMD_COPY_ALL_SAVES_HDD,
    CMD_COPY_SAVES_VMC,
    CMD_COPY_ALL_SAVES_VMC,
    CMD_DUMP_FINGERPRINTS,
    CMD_SAVE_WEBSERVER,
    CMD_UPLOAD_SAVES,
    CMD_DUMP_MC_PS2,
    CMD_DUMP_MC_VMC,
    CMD_DUMP_MC_PS1,
    CMD_RESTORE_MC,

// Export commands
    CMD_EXP_VMP2MCR,
    CMD_EXP_PS2SAVE,
    CMD_EXP_PS1SAVE,
    CMD_EXP_VMC2SAVE,
    CMD_EXP_VMC1SAVE,
    CMD_EXP_PS1_VMP,
    CMD_EXP_PS1_VM1,

// Import commands
    CMD_IMP_SAVE_MC,
    CMD_IMP_VMC2SAVE,
    CMD_IMP_VMC1SAVE,
    CMD_EXTRACT_ARCHIVE,
    CMD_URL_DOWNLOAD,
    CMD_NET_WEBSERVER,
    CMD_NET_LAN_HOST,
    CMD_NET_LAN_CONNECT,

// SFO patches
    SFO_UNLOCK_COPY,
    SFO_CHANGE_TITLE_ID,
};

// Save flags
#define SAVE_FLAG_MEMCARD       1
#define SAVE_FLAG_SELECTED      2
#define SAVE_FLAG_ZIP           4
#define SAVE_FLAG_PS1           8
#define SAVE_FLAG_PS2           16
#define SAVE_FLAG_UPDATED       32
#define SAVE_FLAG_PACKED        64
#define SAVE_FLAG_LOCKED        128
#define SAVE_FLAG_ONLINE        256
#define SAVE_FLAG_VMC           512
#define SAVE_FLAG_PS1CARD       1024
#define SAVE_FLAG_OFFLINE       2048
#define SAVE_FLAG_FTP           4096    // an FTP server backup (with SAVE_FLAG_ONLINE)

enum save_type_enum
{
    FILE_TYPE_NULL,
    FILE_TYPE_MENU,
    FILE_TYPE_PS2,
    FILE_TYPE_PS1,
    FILE_TYPE_VMC,

    // PS1 File Types
    FILE_TYPE_PSV,
    FILE_TYPE_MCS,
    FILE_TYPE_PSX,

    // PS2 File Types
    FILE_TYPE_MAX,
    FILE_TYPE_CBS,
    FILE_TYPE_XPS,
    FILE_TYPE_PSU,

    // ISO Files
    FILE_TYPE_ZIP,
    FILE_TYPE_ISO,
    FILE_TYPE_NET,
};

enum char_flag_enum
{
    CHAR_TAG_NULL,
    CHAR_TAG_PS1,
    CHAR_TAG_PS2,
    CHAR_TAG_UNUSED1,
    CHAR_TAG_VMC,
    CHAR_TAG_UNUSED2,
    CHAR_TAG_APPLY,
    CHAR_TAG_OWNER,
    CHAR_TAG_LOCKED,
    CHAR_TAG_NET,
    CHAR_RES_LF,
    CHAR_TAG_TRANSFER,
    CHAR_TAG_ZIP,
    CHAR_RES_CR,
    CHAR_TAG_PACK,
    CHAR_TAG_WARNING,
    CHAR_BTN_X,
    CHAR_BTN_S,
    CHAR_BTN_T,
    CHAR_BTN_O,
    CHAR_TRP_BRONZE,
    CHAR_TRP_SILVER,
    CHAR_TRP_GOLD,
    CHAR_TRP_PLATINUM,
    CHAR_TRP_SYNC,
};

enum code_type_enum
{
    PATCH_NULL,
    PATCH_GAMEGENIE = APOLLO_CODE_GAMEGENIE,
    PATCH_BSD = APOLLO_CODE_BSD,
    PATCH_PYTHON = APOLLO_CODE_PYTHON,
    PATCH_COMMAND,
    PATCH_SFO,
    PATCH_TROP_UNLOCK,
    PATCH_TROP_LOCK,
};

typedef struct save_entry
{
    char * name;
    char * title_id;
    char * path;
    char * dir_name;
    char * icon;
    uint16_t flags;
    uint16_t type;
    list_t * codes;
} save_entry_t;

typedef struct
{
    list_t * list;
    char path[256];
    char* title;
    uint8_t icon_id;
    void (*UpdatePath)(char *);
    int (*ReadCodes)(save_entry_t *);
    list_t* (*ReadList)(const char*);
} save_list_t;

list_t * ReadUsbList(const char* userPath);
list_t * ReadUserList(const char* userPath);
int get_packed_save_info(const char* path, int* type, char name[64]);
list_t * ReadOnlineList(const char* urlPath);
list_t * ReadDatabaseList(const char* urlPath);
list_t * ReadDatabaseListFiltered(const char* sysPath, int filter);
const char * online_filter_name(int filter);
extern int online_filter;    // Saves Database platform shown (SELECT): 0 = all
list_t * ReadBackupList(const char* userPath);
list_t * ReadVmc1List(const char* userPath);
list_t * ReadVmc2List(const char* userPath);
void UnloadGameList(list_t * list);
char * readTextFile(const char * path);
char * readSavePatch(const char* title_id, char* path, size_t len);
const char* getPythonDataPath(void);
int sortSaveList_Compare(const void* A, const void* B);
int sortSaveList_Compare_Type(const void* A, const void* B);
int sortSaveList_Compare_TitleID(const void* A, const void* B);
int sortCodeList_Compare(const void* A, const void* B);
int ReadCodes(save_entry_t * save);
int ReadVmc1Codes(save_entry_t * save);
int ReadVmc2Codes(save_entry_t * game);

int vmc_read_save_file(const save_entry_t* save, const char* filename, uint8_t** data, size_t* size);
int vmc_write_save_file(const save_entry_t* save, const char* filename, const uint8_t* data, size_t size);
int ReadDatabaseSaves(save_entry_t * game);
int ReadBackupCodes(save_entry_t * bup);

int network_up(void);
int network_get_ip(char* ip, size_t len);
int network_get_netmask(char* mask, size_t len);

// A save's icon as a malloc'd PNG (PS2: its 3D model rendered, PS1: 16x16), or
// NULL. A save on a virtual card needs that card open. lock (if any) is held
// while the save is read.
uint8_t* save_icon_png(const save_entry_t* item, pthread_mutex_t* lock, size_t* png_len);
int http_init(void);
void http_end(void);
int http_download(const char* url, const char* filename, const char* local_dst, int show_progress);

void ftp_init(void);
void ftp_end(void);
int ftp_download(const char* url, const char* filename, const char* local_dst, int show_progress);
int ftp_upload(const char* local_file, const char* url, const char* filename, int show_progress);
int ftp_append(const char* local_file, const char* url, const char* filename);
const char* url_to_display(const char* url, char* buf, size_t size);
int ftp_can_upload(const save_entry_t* save);

int extract_7zip(const char* zip_file, const char* dest_path);
int extract_rar(const char* rar_file, const char* dest_path);
int extract_zip(const char* zip_file, const char* dest_path);
int zip_directory(const char* basedir, const char* inputdir, const char* output_zipfile);
int zip_file(const char* input_file, const char* output_zipfile);
uint8_t* read_zip_buffer_file(const void* zip_data, size_t zip_size, const char* name, size_t* out_size);
uint8_t* extract_psv(const char* zip_file, uint32_t* out_size);

int show_dialog(int dialog_type, const char * format, ...);
int show_multi_dialog(const char** options, const char * msg);
int select_usb_source(void);
void reset_usb_source(void);
const char* usb_source_name(void);
int osk_dialog_get_text(const char* title, char* text, uint32_t size);
void init_progress_bar(const char* msg);
void update_progress_bar(uint64_t progress, const uint64_t total_size, const char* msg);
void end_progress_bar(void);
#define show_message(...)	show_dialog(DIALOG_TYPE_OK, __VA_ARGS__)

// The message (and init_progress_bar's title) is drawn with the ASCII-only mono font: don't translate it with _()
int init_loading_screen(const char* msg);
void stop_loading_screen(void);

void execCodeCommand(code_entry_t* code, const char* codecmd);

int check_memcard_type(const char *mcpath);
int get_save_details(const save_entry_t *save, char** details);

int importCBS(const char *save, const char *mc_path);
int importPSU(const char *save, const char *mc_path);
int importXPS(const char *save, const char *mc_path);
int importMAX(const char *save, const char *mc_path);
int importPSV(const char *save, const char *mc_path);
int importVMC(const char *save, const char *mc_path);
int importPSV_buffer(const uint8_t *savebuf, size_t bufsize, const char* mc_path);

int exportPSU(const char *mc_save, const char* out_path);
int exportPSV(const char *mc_save, const char* out_path);
int exportCBS(const char *mc_save, const char* out_path, const char* title);
int exportMCS(const char* path, const char* fname, const char* dstName);
int exportPS1psv(const char* path, const char* fname, const char* dstName);

int vmc_delete_save(const char* path);

int get_save_protection(const save_entry_t* save);
int set_save_protection(const save_entry_t* save, int protect);
int vmc_export_psv(const char* save, const char* out_path);
int vmc_export_psu(const char* path, const char* output);
int vmc_import_psv(const char *input);
int vmc_import_psu(const char *input);
int vmc_import_xps(const char *input);
int vmc_import_max(const char *input);
int vmc_import_cbs(const char *input);

uint8_t* loadVmcIcon(const char *save, const char* icon);
int psv_resign(const char *src_psv);
void get_psv_filename(char* psvName, const char* path, const char* dirName);
int vmp_resign(const char *src_vmp);

int importPS1psv(const char *save, const char* mc_path, const char* fname);
int importPS1mcs(const char *save, const char* mc_path, const char* fname);
int importPS1psx(const char *save, const char* mc_path, const char* fname);
int importPS1psv_buffer(const uint8_t *data, size_t dataSize, const char* mc_path);
