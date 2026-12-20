#define APOLLO_VERSION          "2.5.0"     //Apollo PS2 version (about menu)

#define MENU_TITLE_OFF			30			//Offset of menu title text from menu mini icon
#define MENU_ICON_OFF 			35          //X Offset to start printing menu mini icon
#define MENU_ANI_MAX 			0x80        //Max animation number
#define MENU_SPLIT_OFF			100			//Offset from left of sub/split menu to start drawing
#define OPTION_ITEM_OFF         500         //Offset from left of settings item/value

enum app_option_type
{
    APP_OPTION_NONE,
    APP_OPTION_BOOL,
    APP_OPTION_LIST,
    APP_OPTION_INC,
    APP_OPTION_CALL,
};

#define STORAGE_AUTO            0

typedef struct
{
	char * name;
	char * * options;
	int type;
	uint8_t * value;
	void(*callback)(int);
} menu_option_t;

typedef struct __attribute__((packed))
{
    char app_name[8];
    char app_ver[8];
    uint8_t music;
    uint8_t doSort;
    uint8_t doAni;
    uint8_t storage;            // External Saves source (STORAGE_AUTO: Auto-detect)
    uint8_t dbglog;
    uint8_t video_mode;     // VIDEO_MODE_*
    uint32_t user_id;
    char save_db[256];
    char ftp_url[256];
} app_config_t;

enum video_mode_enum
{
    VIDEO_MODE_AUTO,    // the console's region: PAL on European/Australian/Russian models
    VIDEO_MODE_NTSC,
    VIDEO_MODE_PAL,
};

extern menu_option_t menu_options[];
extern app_config_t apollo_config;

void log_callback(int sel);
void storage_callback(int sel);
void music_callback(int sel);
void sort_callback(int sel);
void ani_callback(int sel);
void update_callback(int sel);
void video_callback(int sel);
void log_startup(void);
void translate_settings(void);
void clearcache_callback(int sel);
void ftp_url_callback(int sel);
void db_url_callback(int sel);
void upd_appdata_callback(int sel);
