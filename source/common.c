#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <dirent.h>
#include <zlib.h>
#include <kernel.h>
#include <osd_config.h>
#include <rom0_info.h>

#include "types.h"
#include "common.h"

#define TMP_BUFF_SIZE 0x20000

//----------------------------------------
//String Utils
//----------------------------------------
int is_char_integer(char c)
{
	if (c >= '0' && c <= '9')
		return SUCCESS;
	return FAILED;
}

int is_char_letter(char c)
{
	if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
		return SUCCESS;
	return FAILED;
}

//----------------------------------------
//FILE UTILS
//----------------------------------------

int file_exists(const char *path)
{
    struct stat s;

    // CDFS can't be trusted with stat(): it reports the old ioman mode bits
    // (so S_ISREG fails on a real file) and "succeeds" for a missing one.
    // Opening the file is reliable there.
    if (strncmp(path, "cdfs:", 5) == 0)
    {
        FILE *f = fopen(path, "rb");

        if (!f)
            return FAILED;

        fclose(f);
        return SUCCESS;
    }

    if (stat(path, &s) == SUCCESS && S_ISREG(s.st_mode))
        return SUCCESS;

    return (FAILED);
}

int dir_exists(const char *path)
{
    DIR *d;

    if ((d = opendir(path)) != NULL)
    {
        closedir(d);
        return SUCCESS;
    }

    return FAILED;
}

int unlink_secure(const char *path)
{
    if(file_exists(path)==SUCCESS)
    {
        chmod(path, 0777);
        return remove(path);
    }
    return FAILED;
}

/*
* Creates all the directories in the provided path. (can include a filename)
* (directory must end with '/')
*/
int mkdirs(const char* dir)
{
    char path[256];
    snprintf(path, sizeof(path), "%s", dir);

    char* ptr = strrchr(path, '/');
    *ptr = 0;

    if (dir_exists(path) == SUCCESS)
        return SUCCESS;

    ptr = strchr(path, '/');
    if (!ptr)
        return FAILED;
    else
        ptr++;

    while (*ptr)
    {
        while (*ptr && *ptr != '/')
            ptr++;

        char last = *ptr;
        *ptr = 0;

        if (dir_exists(path) == FAILED)
        {
            if (mkdir(path, 0777) < 0)
                return FAILED;
            else
                chmod(path, 0777);
        }

        *ptr++ = last;
        if (last == 0)
            break;

    }

    return SUCCESS;
}

int copy_file(const char* input, const char* output)
{
    size_t read, written;
    FILE *fd, *fd2;

    if (mkdirs(output) != SUCCESS)
        return FAILED;

    if((fd = fopen(input, "rb")) == NULL)
        return FAILED;

    if((fd2 = fopen(output, "wb")) == NULL)
    {
        fclose(fd);
        return FAILED;
    }

    char* buffer = malloc(TMP_BUFF_SIZE);

    if (!buffer)
    {
        fclose(fd);
        fclose(fd2);
        return FAILED;
    }

    do
    {
        read = fread(buffer, 1, TMP_BUFF_SIZE, fd);
        written = fwrite(buffer, 1, read, fd2);
    }
    while ((read == written) && (read == TMP_BUFF_SIZE));

    int ret = (read == written) ? SUCCESS : FAILED;

    // a short read that isn't the end of the file, or a close that can't write out the rest
    if (ferror(fd))
        ret = FAILED;

    free(buffer);
    fclose(fd);
    if (fclose(fd2) != 0)
        ret = FAILED;
    chmod(output, 0777);

    return ret;
}

uint32_t file_crc32(const char* input)
{
    char buffer[TMP_BUFF_SIZE];
    uLong crc = crc32(0L, Z_NULL, 0);
    size_t read;

    FILE* in = fopen(input, "rb");

    if (!in)
        return FAILED;

    do
    {
        read = fread(buffer, 1, TMP_BUFF_SIZE, in);
        crc = crc32(crc, (u8*)buffer, read);
    }
    while (read == TMP_BUFF_SIZE);

    fclose(in);

    return crc;
}

int copy_directory(const char* startdir, const char* inputdir, const char* outputdir)
{
	char fullname[256];
	char out_name[256];
	struct dirent *dirp;
	int len = strlen(startdir);
	DIR *dp = opendir(inputdir);

	if (!dp) {
		return FAILED;
	}

	while ((dirp = readdir(dp)) != NULL) {
		if ((strcmp(dirp->d_name, ".")  != 0) && (strcmp(dirp->d_name, "..") != 0)) {
			snprintf(fullname, sizeof(fullname), "%s%s", inputdir, dirp->d_name);

			if (dirp->d_type == DT_DIR) {
				strcat(fullname, "/");
				if (copy_directory(startdir, fullname, outputdir) != SUCCESS)
				{
					closedir(dp);
					return FAILED;
				}
			} else {
				snprintf(out_name, sizeof(out_name), "%s%s", outputdir, &fullname[len]);
				if (copy_file(fullname, out_name) != SUCCESS)
				{
					closedir(dp);
					return FAILED;
				}
			}
		}
	}
	closedir(dp);

	return SUCCESS;
}

int clean_directory(const char* inputdir)
{
	DIR *d;
	struct dirent *dir;
	char dataPath[256];

	d = opendir(inputdir);
	if (!d)
		return FAILED;

	while ((dir = readdir(d)) != NULL)
	{
		if (strcmp(dir->d_name, ".") != 0 && strcmp(dir->d_name, "..") != 0)
		{
			snprintf(dataPath, sizeof(dataPath), "%s%s", inputdir, dir->d_name);
			unlink_secure(dataPath);
		}
	}
	closedir(d);

	return SUCCESS;
}
/*
//----------------------------------------
//POWER UTILS
//----------------------------------------

int sys_shutdown()
{
    unlink_secure("/dev_hdd0/tmp/turnoff");

    lv2syscall4(379,0x1100,0,0,0);
    return_to_user_prog(int);
}

int sys_reboot()
{
    unlink_secure("/dev_hdd0/tmp/turnoff");

    lv2syscall4(379,0x1200,0,0,0);
    return_to_user_prog(int);
}
*/

//----------------------------------------
//SYSTEM LANGUAGE
//----------------------------------------

// The language set in the console's System Configuration (kept by the kernel
// since OSDSYS loaded it at boot), as a LANGUAGE_xxx value
int get_system_language(void)
{
	ConfigParam config;
	Config2Param config2;
	int lang = configGetLanguage();

	// Consoles with the extra languages (Russian, Korean, Chinese) always
	// report English in ConfigParam; with OSD config version 2 the real one
	// is in Config2Param. Early kernels don't have GetOsdConfigParam2 (it
	// crashes there), and they never have version 2.
	if (lang == LANGUAGE_ENGLISH && !IsT10K())
	{
		GetOsdConfigParam(&config);
		if (config.version == 2)
		{
			GetOsdConfigParam2(&config2, sizeof(config2), 0);
			lang = config2.language;
		}
	}

	LOG("System language: %d", lang);
	return lang;
}

// The code used by the lang_xx.po files for a LANGUAGE_xxx value
const char* get_language_code(int lang)
{
	static const char* const codes[] = {
		"ja", "en", "fr", "es", "de", "it", "nl", "pt",	// LANGUAGE_JAPANESE .. LANGUAGE_PORTUGUESE
		"ru",											// LANGUAGE_RUSSIAN
	};

	// Korean and Chinese need a font with their characters: not supported yet
	if (lang < 0 || lang >= (int)(sizeof(codes) / sizeof(codes[0])))
		return "en";

	return codes[lang];
}
