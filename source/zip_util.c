#include <zip.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <dirent.h>
//#define _UNIX
//#include <unrar.h>
//#include <un7zip.h>

#include "saves.h"
#include "ramcache.h"
#include "udpfs_vfs.h"
#include "common.h"

#define UNZIP_BUF_SIZE 0x10000


void walk_zip_directory(const char* startdir, const char* inputdir, struct zip *zipper)
{
	char fullname[256];	
	struct dirent *dirp;
	int len = strlen(startdir) + 1;
	DIR *dp = opendir(inputdir);

	if (!dp) {
		LOG("Failed to open input directory: '%s'", inputdir);
		return;
	}

	if (strlen(inputdir) > len)
	{
		LOG("Adding folder '%s'", inputdir+len);
		if (zip_dir_add(zipper, inputdir+len, 0) < 0)
		{
			LOG("Failed to add directory to zip: %s", inputdir);
			return;
		}
	}

	while ((dirp = readdir(dp)) != NULL) {
		if ((strcmp(dirp->d_name, ".")  != 0) && (strcmp(dirp->d_name, "..") != 0)) {
			snprintf(fullname, sizeof(fullname), "%s%s", inputdir, dirp->d_name);

			// d_type, not dir_exists(): opendir() also succeeds on a file on
			// the memory card (mc0:/mc1:), so every file was added as a folder
			if (dirp->d_type == DT_DIR) {
				strcat(fullname, "/");
				walk_zip_directory(startdir, fullname, zipper);
			} else {
				struct zip_source *source = zip_source_file(zipper, fullname, 0, 0);
				if (!source) {
					LOG("Failed to source file to zip: %s", fullname);
					continue;
				}
				LOG("Adding file '%s'", fullname+len);
				zip_int64_t zidx = zip_file_add(zipper, &fullname[len], source, 0);
				if (zidx < 0) {
					zip_source_free(source);
					LOG("Failed to add file to zip: %s", fullname);
					continue;
				}
				zip_file_set_external_attributes(zipper, zidx, 0, ZIP_OPSYS_UNIX, (zip_uint32_t)(0100644) << 16);
			}
		}
	}
	closedir(dp);
}

/*
 * The zip is built in memory, then written to the file: libzip would write a
 * temporary file and rename() it, which the RAM cache doesn't support.
 */
static struct zip* zip_mem_open(zip_source_t** zsmem)
{
	struct zip* archive;

	*zsmem = zip_source_buffer_create(0, 0, 0, NULL);
	zip_source_keep(*zsmem); // zip_close will free source, but we want to use its content
	archive = zip_open_from_source(*zsmem, ZIP_TRUNCATE, NULL);

	if (!archive)
		zip_source_free(*zsmem);

	return archive;
}

static int zip_mem_close(struct zip* archive, zip_source_t* zsmem, const char* output_filename)
{
	int ret = zip_close(archive);
	zip_int64_t sz;
	uint8_t* outbuf;

	zip_source_open(zsmem);
	zip_source_seek(zsmem, 0, SEEK_END);
	sz = zip_source_tell(zsmem);
	zip_source_seek(zsmem, 0, SEEK_SET);
	outbuf = malloc(sz);

	zip_source_read(zsmem, outbuf, sz);
	zip_source_close(zsmem);
	zip_source_free(zsmem);

	if (!outbuf || write_buffer(output_filename, outbuf, sz) < 0)
		ret = ZIP_ER_WRITE;

	free(outbuf);

	return (ret == ZIP_ER_OK);
}

int zip_directory(const char* basedir, const char* inputdir, const char* output_filename)
{
	zip_source_t *zsmem;
	struct zip* archive = zip_mem_open(&zsmem);

	LOG("Zipping <%s> to %s...", inputdir, output_filename);
	if (!archive) {
		LOG("Failed to open output file '%s'", output_filename);
		return 0;
	}

	walk_zip_directory(basedir, inputdir, archive);

	return zip_mem_close(archive, zsmem, output_filename);
}

// A zip with one file, stored without its folder
int zip_file(const char* input_file, const char* output_filename)
{
	zip_source_t *zsmem, *source;
	zip_int64_t zidx;
	const char* name = strrchr(input_file, '/') ? strrchr(input_file, '/') + 1 : input_file;
	struct zip* archive = zip_mem_open(&zsmem);

	LOG("Zipping <%s> to %s...", input_file, output_filename);
	if (!archive)
		return 0;

	if ((source = zip_source_file(archive, input_file, 0, 0)) == NULL ||
		(zidx = zip_file_add(archive, name, source, 0)) < 0)
	{
		LOG("Failed to add file to zip: %s", input_file);
		if (source)
			zip_source_free(source);
		zip_discard(archive);
		zip_source_free(zsmem);
		return 0;
	}
	zip_file_set_external_attributes(archive, zidx, 0, ZIP_OPSYS_UNIX, (zip_uint32_t)(0100644) << 16);

	return zip_mem_close(archive, zsmem, output_filename);
}

static int unpack_zip_file(struct zip_file* zfd, const char* path, uint8_t* buf)
{
	FILE* tfd;
	ssize_t read;

	if (!zfd) {
		LOG("Unable to open file in zip.");
		return 0;
	}

	tfd = fopen(path, "wb");
	if(!tfd) {
		zip_fclose(zfd);
		LOG("Error opening file '%s'.", path);
		return 0;
	}

	for(read = zip_fread(zfd, buf, UNZIP_BUF_SIZE); read > 0; read = zip_fread(zfd, buf, UNZIP_BUF_SIZE)) {
		fwrite(buf, read, 1, tfd);
	}

	fclose(tfd);
	zip_fclose(zfd);

	if (read < 0) {
		LOG("Error reading from zip.");
		return 0;
	}

	return 1;
}

/*
 * libzip's zip_open() can't read archives on the PS2 CDFS (an Apollo disc):
 * that driver's stat() is unreliable. Plain fopen/fread works there, so on
 * cdfs: the archive is read whole (database zips are small) and opened from
 * memory. The same goes for zips in the RAM cache. Everywhere else zip_open()
 * is used as before.
 */
static struct zip* open_zip_archive(const char* zip_file, int flags)
{
	uint8_t* data;
	size_t size;
	zip_source_t* src;
	struct zip* archive;

	// Cached zips in RAM (ramcache.c) are only reachable through stdio, too
	// and so are zips on a UDPFS server (read whole, like cdfs:)
	if (strncmp(zip_file, "cdfs:", 5) != 0 && !ramcache_is_path(zip_file) && !udpfs_vfs_is_path(zip_file))
		return zip_open(zip_file, flags, NULL);

	if (read_buffer(zip_file, &data, &size) < 0)
		return NULL;

	// the source takes ownership of data (freep = 1)
	if ((src = zip_source_buffer_create(data, size, 1, NULL)) == NULL)
	{
		free(data);
		return NULL;
	}

	if ((archive = zip_open_from_source(src, flags & ~ZIP_RDONLY, NULL)) == NULL)
		zip_source_free(src);

	return archive;
}

int extract_zip(const char* zip_file, const char* dest_path)
{
	char path[256];
	uint8_t* buffer;
	struct zip* archive = open_zip_archive(zip_file, ZIP_RDONLY | ZIP_CHECKCONS);
	int files;

	if (!archive)
	{
		LOG("Failed to open ZIP file '%s'", zip_file);
		return 0;
	}

	files = zip_get_num_entries(archive, 0);

	if (files <= 0) {
		LOG("Empty ZIP file.");
		zip_close(archive);
		return 0;
	}

	buffer = malloc(UNZIP_BUF_SIZE);
	if (!buffer)
	{
		zip_close(archive);
		return 0;
	}

	init_progress_bar("Extracting files...");
	LOG("Extracting %s to <%s>...", zip_file, dest_path);

	for (int i = 0; i < files; i++) {
		const char* filename = zip_get_name(archive, i, 0);
		if (!filename)
			continue;

		update_progress_bar(i+1, files, filename);
		LOG("Unzip [%d/%d] '%s'...", i+1, files, filename);

		if (filename[0] == '/')
			filename++;

		snprintf(path, sizeof(path)-1, "%s%s", dest_path, filename);
		mkdirs(path);

		if (filename[strlen(filename) - 1] == '/')
			continue;

		if(!unpack_zip_file(zip_fopen_index(archive, i, 0), path, buffer)) {
			free(buffer);
			zip_close(archive);
			end_progress_bar();
			return 0;
		}
	}

	free(buffer);
	zip_close(archive);
	end_progress_bar();

	return files;
}

uint8_t* extract_psv(const char* zip_file, uint32_t* out_size)
{
	char path[256];
	uint8_t* buffer;
	zip_stat_t stat;
	zip_file_t* zfd;
	struct zip* archive = open_zip_archive(zip_file, ZIP_CHECKCONS);

	if (!archive)
		return NULL;

	if (zip_stat_index(archive, 0, 0, &stat) != ZIP_ER_OK || strstr(stat.name, ".PSV") == NULL) {
		LOG("Failed to stat file in zip.");
		zip_close(archive);
		return NULL;
	}

	buffer = malloc(stat.size);
	if (!buffer)
	{
		zip_close(archive);
		return NULL;
	}

	LOG("Extracting %s to memory (%ld bytes)...", stat.name, stat.size);

	zfd = zip_fopen_index(archive, 0, 0);
	if(!zfd) {
		zip_close(archive);
		free(buffer);
		return NULL;
	}

	if (zip_fread(zfd, buffer, stat.size) != stat.size) {
		free(buffer);
		buffer = NULL;
	}

	zip_fclose(zfd);
	zip_close(archive);
	*out_size = stat.size;

	return buffer;
}

/*
void callback_7z(const char* fileName, unsigned long fileSize, unsigned fileNum, unsigned numFiles)
{
    LOG("Extracted: %s (%ld bytes)", fileName, fileSize);
    update_progress_bar(fileNum, numFiles, fileName);
}

int extract_7zip(const char* fpath, const char* dest_path)
{
	int ret;

	LOG("Extracting 7-Zip (%s) to <%s>...", fpath, dest_path);
	init_progress_bar("Extracting files...");

	// Extract 7-Zip archive contents
	ret = Extract7zFileEx(fpath, dest_path, &callback_7z, 0x10000);
	end_progress_bar();

	return (ret == SUCCESS);
}

int extract_rar(const char* rarFilePath, const char* dstPath)
{
	int err = 0;
	HANDLE hArcData; //Archive Handle
	struct RAROpenArchiveDataEx rarOpenArchiveData;
	struct RARHeaderDataEx rarHeaderData;

	memset(&rarOpenArchiveData, 0, sizeof(rarOpenArchiveData));
	memset(&rarHeaderData, 0, sizeof(rarHeaderData));
	rarOpenArchiveData.ArcName = (char*) rarFilePath;
	rarOpenArchiveData.OpenMode = RAR_OM_EXTRACT;

	hArcData = RAROpenArchiveEx(&rarOpenArchiveData);
	if (rarOpenArchiveData.OpenResult != ERAR_SUCCESS)
	{
		LOG("OpenArchive '%s' Failed!", rarOpenArchiveData.ArcName);
		return 0;
	}

	LOG("UnRAR Extract %s to '%s'...", rarFilePath, dstPath);
	init_progress_bar("Extracting files...");

	while (RARReadHeaderEx(hArcData, &rarHeaderData) == ERAR_SUCCESS)
	{
		LOG("Extracting '%s' (%ld bytes)", rarHeaderData.FileName, rarHeaderData.UnpSize + (((uint64_t)rarHeaderData.UnpSizeHigh) << 32));
		update_progress_bar(0, 1, rarHeaderData.FileName);

		if (RARProcessFile(hArcData, RAR_EXTRACT, (char*) dstPath, NULL) != ERAR_SUCCESS)
		{
			err++;
			LOG("ERROR: UnRAR Extract Failed!");
			continue;
		}
		update_progress_bar(1, 1, rarHeaderData.FileName);
	}
	end_progress_bar();

	RARCloseArchive(hArcData);
	return (err == ERAR_SUCCESS);
}
*/

/*
 * Reads one file from a zip archive in memory (e.g. embedded in the ELF), as
 * a 0-terminated buffer to free. Returns NULL if it isn't there.
 */
uint8_t* read_zip_buffer_file(const void* zip_data, size_t zip_size, const char* name, size_t* out_size)
{
	zip_source_t* src;
	zip_t* archive;
	zip_file_t* zf;
	zip_stat_t st;
	uint8_t* data = NULL;

	// read in place (freep = 0)
	if ((src = zip_source_buffer_create(zip_data, zip_size, 0, NULL)) == NULL)
		return NULL;

	if ((archive = zip_open_from_source(src, ZIP_RDONLY, NULL)) == NULL)
	{
		zip_source_free(src);
		return NULL;
	}

	if (zip_stat(archive, name, ZIP_FL_NOCASE, &st) == 0 && (zf = zip_fopen_index(archive, st.index, 0)) != NULL)
	{
		data = malloc(st.size + 1);
		if (data && zip_fread(zf, data, st.size) == (zip_int64_t) st.size)
		{
			data[st.size] = 0;
			if (out_size)
				*out_size = st.size;
		}
		else
		{
			free(data);
			data = NULL;
		}
		zip_fclose(zf);
	}

	// closing the archive frees the source too
	zip_close(archive);
	return data;
}
