/*
 * BlueSCSI v2 IRIX and Linux toolbox
 */
#include "bstoolbox.h"

int device_list[8];
int verbose = 0;
ToolboxFileEntry files[MAX_FILES];
int files_count = 0;
static int toolbox_caps = 0;	/* capability flags, 0 = firmware before v2026.02 */
static int fixed_list = 0;	/* firmware before v2024.10, see bluescsi_inquiry(). Up to
				   v2024.04 file lists are always 4096 bytes and list_devices
				   answers without data; later lists are shorter, then the
				   rest of the 4096 bytes just does not come */
#define FIXED_LIST_SIZE 4096
static int inquiry_type;	/* peripheral device type of the opened device */

static int bluescsi_listfiles(int dev, int print);
static int bluescsi_getfile(int dev, int idx, char *outdir);
static int bluescsi_getdebug(int dev);
static int bluescsi_setdebug(int dev, int value);

static unsigned long long size_to_long(const unsigned char size[5])
{
        int i;
        unsigned long long result = 0;
        for (i = 0; i < 5; i++)
        {
                result = (result << 8) | size[i];
        }
        return result;
}

/*
 * BLUESCSI_TOOLBOX_METADATA (0xD9) Subcommands
 */

/* Subcommand 0x00 - List Devices */
static int bluescsi_metadata_list_devices(int dev, unsigned char dev_map[8])
{
	unsigned char cmd[10];
	unsigned char buf[8];
	int i;

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = BLUESCSI_TOOLBOX_METADATA;
	cmd[1] = BLUESCSI_TOOLBOX_METADATA_LIST_DEVICES;
	cmd[8] = 0x08; /* Allocation length = 8 bytes */

	memset(buf, 0xFF, sizeof(buf));

	if (scsi_send_command(dev, cmd, sizeof(cmd), buf, sizeof(buf)) != 0)
	{
		if (verbose)
			fprintf(stderr, "Error: metadata list_devices command failed - %s\n", strerror(errno));
		return -1;
	}

	for (i = 0; i < 8; i++)
	{
		dev_map[i] = buf[i];
	}

	return 0;
}

/* Subcommand 0x01 - Get Capabilities */
static int bluescsi_metadata_get_capabilities(int dev, unsigned char *api_ver, unsigned char *caps)
{
	unsigned char cmd[10];
	unsigned char buf[8];

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = BLUESCSI_TOOLBOX_METADATA;
	cmd[1] = BLUESCSI_TOOLBOX_METADATA_GET_CAP;
	cmd[8] = 0x08; /* Allocation length = 8 bytes */

	memset(buf, 0, sizeof(buf));

	if (scsi_send_command(dev, cmd, sizeof(cmd), buf, sizeof(buf)) != 0)
	{
		/* Legacy devices return CHECK_CONDITION: default to API v0 and no capabilities */
		if (verbose)
			fprintf(stdout, "Metadata get_capabilities unsupported, assuming legacy device (API v0, no caps)\n");
		*api_ver = 0;
		*caps = 0;
		return 0;
	}

	/* Older firmware ignores the subcommand and answers with its device
	 * list. Bytes 2-7 of the real answer are reserved and zero. */
	if (buf[2] || buf[3] || buf[4] || buf[5] || buf[6] || buf[7] || (buf[1] & ~0x07))
	{
		if (verbose)
			fprintf(stdout, "Metadata get_capabilities not understood, assuming legacy device\n");
		*api_ver = 0;
		*caps = 0;
		return 0;
	}

	*api_ver = buf[0];
	*caps = buf[1];

	if (verbose)
	{
		fprintf(stdout, "Toolbox Metadata API Version: %u\n", *api_ver);
		fprintf(stdout, "Capability Flags: 0x%02X\n", *caps);
		fprintf(stdout, " - CAP_LARGE_TRANSFERS: %s\n", (*caps & 0x01) ? "Yes" : "No");
		fprintf(stdout, " - CAP_LARGE_SEND     : %s\n", (*caps & 0x02) ? "Yes" : "No");
		fprintf(stdout, " - CAP_SET_WORKING_DIR: %s\n", (*caps & 0x04) ? "Yes" : "No");
	}

	return 0;
}

static int bluescsi_metadata_set_working_dir(int dev, const char *path)
{
	unsigned char cmd[10];
	unsigned char pathbuf[65];
	size_t path_len;
	int ret;

	if (verbose)
		fprintf(stdout, "Setting working directory to: %s\n", path);

	path_len = (path != NULL) ? strlen(path) : 0;
	if (path_len > 64)
	{
		fprintf(stderr, "Error: working directory path exceeds maximum length of 64 bytes\n");
		return -1;
	}
	else if (path_len == 0)
	{
		fprintf(stdout, "Error: set working dir path_len was zero\n");
		return -1;
	}

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = BLUESCSI_TOOLBOX_METADATA;
	cmd[1] = BLUESCSI_TOOLBOX_METADATA_SET_WDIR;
	cmd[8] = (unsigned char)path_len; /* Path length in bytes (DATA_OUT) */


	/* Copy the path into a writable buffer: some pass through drivers
	 * (SINIX sadm) refuse a DATA_OUT buffer in read-only memory, such as
	 * the string literal "/" from bluescsi_get_log(), with EPERM */
	memset(pathbuf, 0, sizeof(pathbuf));
	memcpy(pathbuf, path, path_len);
	ret = scsi_send_commandw(dev, cmd, sizeof(cmd), pathbuf, (int)path_len);
	if (ret != 0)
	{
		fprintf(stderr, "Error: set_working_dir failed - %s\n", strerror(errno));
		return -1;
	}

	return 0;
}

static char *bluescsi_metadata_get_working_dir(int dev)
{
        unsigned char cmd[10];
        unsigned char buf[256];
        char *wdir;
        size_t req_len;
        int ret;

        req_len = 64; /* the firmware returns at most 64 bytes (MAX_FILE_PATH) */

        memset(cmd, 0, sizeof(cmd));
        cmd[0] = BLUESCSI_TOOLBOX_METADATA;
        cmd[1] = BLUESCSI_TOOLBOX_METADATA_GET_WDIR;
        cmd[7] = (unsigned char)((req_len >> 8) & 0xFF);
        cmd[8] = (unsigned char)(req_len & 0xFF);

        memset(buf, 0, sizeof(buf));

        ret = scsi_send_command(dev, cmd, sizeof(cmd), buf, (int)req_len);
        if (ret != 0)
        {
                fprintf(stderr, "Error: get_working_dir failed - %s\n", strerror(errno));
                return NULL;
        }

        buf[255] = '\0';

        wdir = (char *)malloc(strlen((char *)buf) + 1);
        if (wdir == NULL)
        {
                fprintf(stderr, "Error: Memory allocation failed for working directory string\n");
                return NULL;
        }

        strcpy(wdir, (char *)buf);

        if (verbose)
                fprintf(stdout, "Current working directory: %s\n", wdir);

        return wdir;
}

static int need_cap(int flag, const char *what)
{
	if (toolbox_caps & flag)
		return 0;
	fprintf(stderr, "Error: %s needs newer BlueSCSI firmware (v2026.02 or later)\n", what);
	return -1;
}

static void bluescsi_print_wdir (int dev)
{
	if (need_cap(0x04, "the working directory") != 0)
		return;

	fprintf (stdout, "BlueSCSI working directory: %s\n", bluescsi_metadata_get_working_dir(dev));
}

static int bluescsi_set_wdir (int dev, char *outdir)
{
	if (need_cap(0x04, "the working directory") != 0)
		return -1;

	return bluescsi_metadata_set_working_dir (dev, outdir);
}

/*
 * Subcommand 0x04 - Remove File
 */
static int bluescsi_remove_file(int dev, int file_num)
{
	unsigned char cmd[10];

	if (verbose)
		fprintf(stdout, "Removing file number: %d\n", file_num);

	if (file_num < 0 || file_num > 255)
	{
		fprintf(stderr, "Error: file number %d out of range (0-255)\n", file_num);
		return -1;
	}

	memset(cmd, 0, sizeof(cmd));
	cmd[0] = BLUESCSI_TOOLBOX_METADATA;
	cmd[1] = BLUESCSI_TOOLBOX_METADATA_REMOVE_FILE;
	cmd[8] = (unsigned char)file_num;

	if (scsi_send_command(dev, cmd, sizeof(cmd), NULL, 0) != 0)
	{
		fprintf(stderr, "Error: metadata remove_file failed - %s\n", strerror(errno));
		return -1;
	}

	if (verbose)
		fprintf(stdout, "File #%d successfully removed.\n", file_num);

	return 0;
}

/* Helper function that stores the current working dir, 
 * switches to / and grabs the log */
static int bluescsi_get_log(int dev, const char *outdir)
{
	char *orig_wdir = NULL;
	char log_filepath[1024];
	int log_idx = -1;
	int i;
	int ret = 0;
	int orig_debug;
	FILE *fd;
	int ch;

	if (need_cap(0x04, "reading the log") != 0)
		return -1;

	/* 1. Get and store original working directory */
	orig_wdir = bluescsi_metadata_get_working_dir(dev);
	if (orig_wdir == NULL)
	{
		fprintf(stderr, "Error: get_log couldn't determine original working directory\n");
		return -1;
	}

	/* With debug logging on, every command of the transfer below is
	 * appended to log.txt while it is read. Switch it off meanwhile. */
	orig_debug = bluescsi_getdebug(dev);
	if (orig_debug > 0 && bluescsi_setdebug(dev, 0) != 0)
	{
		fprintf(stderr, "Error: get_log couldn't switch debug logging off\n");
		free(orig_wdir);
		return -1;
	}

	/* 2. Change working directory to root ("/") */
	if (bluescsi_metadata_set_working_dir(dev, "/") != 0)
	{
		fprintf(stderr, "Error: get_log couldn't change working directory to root\n");
		if (orig_debug > 0)
			bluescsi_setdebug(dev, orig_debug);
		free(orig_wdir);
		return -1;
	}

	/* 3. List files in root directory to locate "log.txt" */
	if (bluescsi_listfiles(dev, PRINT_OFF) != 0)
	{
		fprintf(stderr, "Error: get_log failed to list root directory files\n");
		ret = -1;
		goto restore_wdir;
	}

	for (i = 0; i < files_count; i++)
	{
		if (strcasecmp(files[i].name, "log.txt") == 0)
		{
			log_idx = files[i].index;
			break;
		}
	}

	if (log_idx == -1)
	{
		fprintf(stderr, "Error: log.txt not found in root directory\n");
		ret = -1;
		goto restore_wdir;
	}

	/* 4. Download log.txt directly into specified output directory */
	if (bluescsi_getfile(dev, log_idx, (char *)outdir) != 0)
	{
		fprintf(stderr, "Error: get_log failed to fetch log file\n");
		ret = -1;
		goto restore_wdir;
	}

	/* Construct local path to read log.txt from outdir */
	if (outdir != NULL && strlen(outdir) > 0 && outdir[strlen(outdir) - 1] == '/')
		sprintf(log_filepath, "%slog.txt", outdir);
	else
		sprintf(log_filepath, "%s/log.txt", (outdir && strlen(outdir) > 0) ? outdir : ".");

	/* 5. Print log.txt contents to stdout */
	fd = fopen(log_filepath, "r");
	if (fd == NULL)
	{
		fprintf(stderr, "Error: get_log couldn't open fetched log file %s\n", log_filepath);
		ret = -1;
		goto restore_wdir;
	}

	while ((ch = fgetc(fd)) != EOF)
	{
		fputc(ch, stdout);
	}
	fclose(fd);

	/* Clean up downloaded log file */
	//unlink(log_filepath);

restore_wdir:
	/* 6. Restore original working directory */
	if (bluescsi_metadata_set_working_dir(dev, orig_wdir) != 0)
	{
		fprintf(stderr, "Warning: failed to restore working directory to %s\n", orig_wdir);
		ret = -1;
	}
	if (orig_debug > 0 && bluescsi_setdebug(dev, orig_debug) != 0)
	{
		fprintf(stderr, "Warning: failed to switch debug logging back on\n");
		ret = -1;
	}

	free(orig_wdir);
	return ret;
}
/*
 * Sending Files (Host -> BlueSCSI / shared)
 */
static int bluescsi_sendfile(int dev, char *path)
{
	char cmd[10] = { BLUESCSI_TOOLBOX_SEND_FILE_PREP, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	char filename[NAME_BUF_SIZE];
	char *base_name;
	char *send_buf;
	long int bytes_read = 0;
	long int actual_read = 0;
	long int blk_offset = 0; /* Offset in 512-byte blocks */
	long int max_chunk;
	int num_blocks;
	int ret;
	FILE *fd;
	long int filesize;
	struct stat st;

	if (verbose)
		fprintf(stdout, "sendfile: %s\n", path);

	/* Extract base filename */
	base_name = strrchr(path, '/');
	if (base_name == NULL) {
		base_name = path;
	} else {
		base_name++;
	}

	if (strlen(base_name) >= NAME_BUF_SIZE) {
		fprintf(stderr, "Error: sendfile Filename too long: %s\n", base_name);
		return -1;
	}

	memset(filename, 0, NAME_BUF_SIZE);
	strncpy(filename, base_name, NAME_BUF_SIZE - 1);

	/* Older firmware (no capability flags) writes to the root directory of
	 * the SD card, next to the disk images, if /shared does not exist, and
	 * does not truncate an existing file. Both cannot be undone, so insist
	 * on a visible, not empty directory and on a new name. */
	if (toolbox_caps == 0)
	{
		int i;

		if (bluescsi_listfiles(dev, PRINT_OFF) != 0)
			return 1;
		if (files_count == 0)
		{
			fprintf(stderr, "Error: no files in /shared. With this firmware it must exist and hold at\n"
			                "least one file before anything is sent. Create it on the SD card.\n");
			return 1;
		}
		for (i = 0; i < files_count; i++)
			if (strcasecmp(files[i].name, base_name) == 0)
			{
				fprintf(stderr, "Error: %s exists, this firmware cannot replace files properly\n", base_name);
				return 1;
			}
	}

	/* Open file */
	fd = fopen(path, "rb");
	if (fd == NULL) {
		fprintf(stderr, "Error: sendfile couldn't open %s\n", path);
		return 1;
	}

	if (stat(path, &st) == 0) {
		if (verbose)
			printf("File size of %s is %lld bytes\n", filename, (long long)st.st_size);
	} else {
		fprintf(stderr, "Error: sendfile couldn't stat %s\n", path);
		fclose(fd);
		return 1;
	}
	filesize = st.st_size;

	/* 1. Send BLUESCSI_TOOLBOX_SEND_FILE_PREP (0xD3) */
	if (scsi_send_commandw(dev, (unsigned char *)cmd, SCSI_CMD_LENGTH, (unsigned char *)filename, 33) != 0) {
		fprintf(stderr, "Error: sendfileprep failed - %s\n", strerror(errno));
		fclose(fd);
		return 1;
	}

	send_buf = (char *)malloc(SEND_BUF_SIZE);
	if (send_buf == NULL) {
		fprintf(stderr, "Error: sendfile couldn't allocate send buffer\n");
		fclose(fd);
		return 1;
	}

	/* Without CAP_LARGE_SEND one 512-byte block per command */
	max_chunk = (toolbox_caps & 0x02) ? SEND_BUF_SIZE : SEND_BLOCK_SIZE;

	/* 2. Send Data Blocks via BLUESCSI_TOOLBOX_SEND_FILE_10 (0xD4) */
	while (bytes_read < filesize) {
		long int chunk = (filesize - bytes_read) < max_chunk ? (filesize - bytes_read) : max_chunk;
		memset(send_buf, 0, SEND_BUF_SIZE);

		actual_read = fread(send_buf, 1, chunk, fd);
		if (actual_read <= 0) {
			fprintf(stderr, "Error: fread failed or returned 0 at offset %ld\n", bytes_read);
			free(send_buf);
			fclose(fd);
			return 1;
		}

		memset(cmd, 0, sizeof(cmd));
		cmd[0] = BLUESCSI_TOOLBOX_SEND_FILE_10;

		/* CDB[3..5]: 24-bit big endian block offset (512-byte blocks) */
		cmd[3] = (unsigned char)((blk_offset >> 16) & 0xFF);
		cmd[4] = (unsigned char)((blk_offset >>  8) & 0xFF);
		cmd[5] = (unsigned char)((blk_offset      ) & 0xFF);

		if ((toolbox_caps & 0x02) && actual_read % SEND_BLOCK_SIZE == 0) {
			/* Block Mode: Transfer size = CDB[6] * 512 bytes */
			num_blocks = actual_read / SEND_BLOCK_SIZE;
			cmd[1] = 0;
			cmd[2] = 0;
			cmd[6] = (unsigned char)(num_blocks & 0xFF);
		} else {
			/* Legacy Mode: CDB[6] = 0, CDB[1..2] = raw byte count */
			num_blocks = (actual_read + SEND_BLOCK_SIZE - 1) / SEND_BLOCK_SIZE;
			cmd[1] = (unsigned char)((actual_read >> 8) & 0xFF);
			cmd[2] = (unsigned char)(actual_read & 0xFF);
			cmd[6] = 0;
		}

		ret = scsi_send_commandw(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)send_buf, actual_read);
		if (ret != 0) {
			fprintf(stderr, "Error: sendfile10 failed at block %ld - %s\n", blk_offset, strerror(errno));
			free(send_buf);
			fclose(fd);
			return 1;
		}

		bytes_read += actual_read;
		blk_offset += num_blocks;
	}

	free(send_buf);

	/* 3. Send BLUESCSI_TOOLBOX_SEND_FILE_END (0xD5) */
	memset(cmd, 0, sizeof(cmd));
	cmd[0] = BLUESCSI_TOOLBOX_SEND_FILE_END;

	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), NULL, 0) != 0) {
		fprintf(stderr, "Error: sendfileend failed - %s\n", strerror(errno));
		fclose(fd);
		return 1;
	}

	fclose(fd);
	return 0;
}

/*
 * Debug control
 */
static int bluescsi_getdebug (int dev)
{
	int ret;
	char cmd[10] = {BLUESCSI_TOOLBOX_TOGGLE_DEBUG, 0, 0, 0, 0, 0, 0, 0, 0, 0};	
	char buf[1];
	cmd[1] = DEBUG_GET;
	memset(buf, 0, sizeof(buf));
	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)buf, sizeof(buf)) != 0)
	{
		fprintf (stderr, "Error: getdebug failed - %s\n", strerror(errno));
		return -1;
	}
	ret = buf[0];
	return ret;
}

static int bluescsi_setdebug (int dev, int value)
{
	char cmd[10] = {BLUESCSI_TOOLBOX_TOGGLE_DEBUG, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	
	if (value > 1)
		value = 1;
	else if (value < 0)
		value = 0;
	cmd[1] = DEBUG_SET;
	cmd[2] = value;
	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)NULL, 0) != 0)
	{
		fprintf (stderr, "Error: BlueSCSI setdebug failed - %s\n", strerror(errno));
		return -1;
	}

	if (verbose)
		fprintf (stdout, "Debug mode set to: %i\n", bluescsi_getdebug (dev));
	return 0;
}

static int bluescsi_countfiles(int dev)
{
	char cmd[10] = {BLUESCSI_TOOLBOX_COUNT_FILES, 0, 0, 0, 0, 0, 0, 0, 0, 0};	
	char buf[1];
	int ret;
	memset(buf, 0, sizeof(buf));
	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)buf, sizeof(buf)) != 0)
	{
		fprintf (stderr, "Error: countfiles failed - %s\n", strerror(errno));
		return -1;
	}
	ret = buf[0]; 
	return ret;
}

static int bluescsi_countcds(int dev)
{
	char cmd[10] = {BLUESCSI_TOOLBOX_COUNT_CDS, 0, 0, 0, 0, 0, 0, 0, 0, 0};	
	char buf[1];
	int ret;
	memset(buf, 0, sizeof(buf));
	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)buf, sizeof(buf)) != 0)
	{
		fprintf (stderr, "Error: countcds failed - %s\n", strerror(errno));
		return -1;
	}
	ret = buf[0];
	if (ret < 0 || ret > MAX_FILES)
	{
		fprintf (stderr,"Error: countcds invalid count %i\n", ret);
		return -1;
	}
	return ret;
}

static int bluescsi_setnextcd(int dev, int num)
{
	int max_cds;
	char cmd[10];
	memset(cmd, 0, sizeof(cmd));	
	max_cds = bluescsi_countcds(dev);
	cmd[0] = BLUESCSI_TOOLBOX_SET_NEXT_CD;

	if (num < 0 || num > max_cds)
	{
		fprintf (stderr, "setnextcd: %i is out of range of max %i\n", num, max_cds);
		return 1;
	}

	cmd[1] = num;
	if (verbose)
		fprintf (stdout, "%i set as next CD\n", cmd[1]);	
	if (scsi_send_command(dev, (unsigned char *)cmd, 10, (unsigned char *)NULL, 0) != 0)
	{
		fprintf (stderr, "Error: setnextcd failed - %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

static int bluescsi_listcds(int dev)
{
	char cmd[10] = {BLUESCSI_TOOLBOX_MODE_CDS, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	char *buf;
	int i, j;
	int buf_size;
	int num_cds;

	num_cds = bluescsi_countcds (dev);
	if (num_cds < 0 || num_cds > MAX_FILES)
	{
		fprintf (stderr, "Error: CD number requested invalid: %i\n", num_cds);
		return -1;
	}
	fprintf (stdout, "Found %i CDs\n", num_cds);
	if (num_cds == 0)
		return 0;
	buf_size = fixed_list ? FIXED_LIST_SIZE : sizeof(ToolboxFileEntry) * num_cds;
	
	buf = (char *)malloc(buf_size);
	if (buf == NULL)
	{
		fprintf (stderr, "Error: failed to malloc %i bytes: - %s\n", buf_size, strerror(errno));
		return -1;
	}

	memset(buf, 0, buf_size);
	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)buf, buf_size) != 0)
	{
		fprintf (stderr, "Error: listcds failed - %s\n", strerror(errno));
		free(buf);
		return -1;
	}
	j = 0;
	for (i = 0; i < (int)sizeof(ToolboxFileEntry) * num_cds; i++)
	{
		if (j == 0)
			fprintf (stdout, "#%i ", (buf[i]));
		if (j >= 2 && j <= 34)
			fprintf (stdout, "%c", buf[i]);
		j++;
		if (j >= sizeof(ToolboxFileEntry))
		{
			j = 0;
			fprintf (stdout, "\n");
		}
	}
	fprintf (stdout, "\n");
	free(buf);
	return 1;
}

static int bluescsi_listfiles(int dev, int print)
{
	char cmd[10] = {BLUESCSI_TOOLBOX_MODE_FILES, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	char *buf;
	int i;
	int buf_size;
	int num_files;
	
	if (verbose)
		fprintf (stdout, "Listing files on dev %d\n", dev);

	num_files = bluescsi_countfiles (dev);
	if (num_files < 0 || num_files > MAX_FILES)
	{
		fprintf (stderr, "Error: listfiles num_files invalid: %i\n", num_files);
		return -1;
	}
	files_count = num_files;
	if (verbose)
		fprintf (stdout, "Found %i files\n", num_files);
	if (num_files == 0)
	{
		if (print)
			fprintf (stdout, "No files\n");
		return 0;
	}
	buf_size = fixed_list ? FIXED_LIST_SIZE : sizeof(ToolboxFileEntry) * num_files;
	
	buf = (char *)malloc(buf_size);
	if (buf == NULL)
	{
		fprintf (stderr, "Error: failed to malloc %i bytes: - %s\n", buf_size, strerror(errno));
		return -1;
	}

	memset(buf, 0, buf_size);
	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)buf, buf_size) != 0)
	{
		fprintf (stderr, "Error: listfiles failed - %s\n", strerror(errno));
		free(buf);
		return -1;
	}

	for (i = 0; i < num_files; i++) {
		memcpy(&files[i], buf + i * sizeof(ToolboxFileEntry), sizeof(ToolboxFileEntry));
		files[i].name[sizeof(files[i].name) - 1] = '\0';
	}
	free(buf);

	if (verbose || print)
	{	
		for (i = 0; i < num_files; i++) {
			/* type 0x00 = directory; its size is only the cluster size */
			if (files[i].type == 0x00)
				fprintf (stdout, "#%i %s/ (directory)\n", files[i].index, files[i].name);
			else
				fprintf (stdout, "#%i %s %llu bytes\n", files[i].index, files[i].name, size_to_long(files[i].size));
		}
	}
	return 0;
}

/*
 * Receiving Files (BlueSCSI /shared -> Host)
 * BLUESCSI_TOOLBOX_GET_FILE (0xD1)
 */
static int bluescsi_getfile(int dev, int idx, char *outdir)
{
	char cmd[10];
	char *buf;
	FILE *fd;
	char *filename;
	unsigned long long total_bytes;
	unsigned long long total_blocks;
	unsigned long long blk_offset = 0;
	unsigned long long bytes_written = 0;
	unsigned long long blocks_remaining;
	size_t bytes_to_read;
	size_t bytes_to_write;
	int blocks_to_req;
	int max_blocks;
	int ret;

	if (strlen(outdir) < 1)
		strcpy(outdir, "./");

	if (bluescsi_listfiles(dev, 0) != 0)
	{
		fprintf(stderr, "Error: getfile couldn't listfiles\n");
		return -1;
	}

	if (idx < 0 || idx >= files_count)
	{
		fprintf(stderr, "Error: invalid file index %d\n", idx);
		return -1;
	}

	if (files[idx].type == 0x00)
	{
		fprintf(stderr, "Error: %s is a directory\n", files[idx].name);
		return -1;
	}

	total_bytes = size_to_long(files[idx].size);
	if (verbose)
		fprintf(stdout, "getfile :#%i %s %llu bytes\n", files[idx].index, files[idx].name, total_bytes);

	filename = (char *)malloc(strlen(outdir) + strlen(files[idx].name) + 2);
	if (filename == NULL)
	{
		fprintf(stderr, "Error: malloc failed for filename\n");
		return -1;
	}

	if (outdir[strlen(outdir) - 1] == '/')
		sprintf(filename, "%s%s", outdir, files[idx].name);
	else
		sprintf(filename, "%s/%s", outdir, files[idx].name);

	fprintf(stdout, "Fetching %s (%llu bytes)\n", files[idx].name, total_bytes);
	fd = fopen(filename, "wb");
	if (fd == NULL)
	{
		fprintf(stderr, "Error: getfile couldn't open %s\n", filename);
		free(filename);
		return -1;
	}

	if (total_bytes == 0)
	{
		fclose(fd);
		free(filename);
		return 0;
	}

	buf = (char *)malloc(GET_BUF_SIZE);
	if (buf == NULL)
	{
		fprintf(stderr, "Error: malloc failed for receive buffer\n");
		fclose(fd);
		free(filename);
		return -1;
	}

	/* Total 4096-byte blocks required */
	total_blocks = (total_bytes + GET_BLOCK_SIZE - 1) / GET_BLOCK_SIZE;

	/* Without CAP_LARGE_TRANSFERS the block count in the CDB is ignored and
	 * one block comes back, whatever was asked for */
	max_blocks = (toolbox_caps & 0x01) ? GET_BLOCKS_PER_XFER : 1;

	while (blk_offset < total_blocks)
	{
		blocks_remaining = total_blocks - blk_offset;
		blocks_to_req = (blocks_remaining < max_blocks) ? (int)blocks_remaining : max_blocks;

		/* ALWAYS request full block aligned size over SCSI DMA to prevent bus hangs */
		bytes_to_read = (size_t)blocks_to_req * GET_BLOCK_SIZE;

		/* Determine actual file payload bytes to extract from this chunk */
		if (bytes_written + bytes_to_read > total_bytes)
			bytes_to_write = (size_t)(total_bytes - bytes_written);
		else
			bytes_to_write = bytes_to_read;

		memset(cmd, 0, sizeof(cmd));
		cmd[0] = BLUESCSI_TOOLBOX_GET_FILE;
		cmd[1] = (unsigned char)(idx & 0xFF);
		cmd[2] = (unsigned char)((blk_offset >> 24) & 0xFF);
		cmd[3] = (unsigned char)((blk_offset >> 16) & 0xFF);
		cmd[4] = (unsigned char)((blk_offset >>  8) & 0xFF);
		cmd[5] = (unsigned char)((blk_offset      ) & 0xFF);
		cmd[6] = (unsigned char)(blocks_to_req & 0xFF);

		memset(buf, 0, GET_BUF_SIZE);
		/* The host buffer always covers the whole request. The firmware
		 * sends what the file holds NOW: for a file that grew since the
		 * listing (log.txt with Debug=1 grows with every command) that is
		 * more than the listed rest. A buffer cut to the listed rest then
		 * overflows; on a Siemens Nixdorf RM200 (SYM53C810, synchronous)
		 * the driver reset the bus in the middle of the data phase and the
		 * BlueSCSI did not recover (BlueSCSI-v2 issue 467).
		 * Only the listed bytes are written to the output file. */
		ret = scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)buf, (int)bytes_to_read);
		if (ret != 0)
		{
			fprintf(stderr, "Error: getfile failed during transfer at block %llu - %s\n", blk_offset, strerror(errno));
			fclose(fd);
			free(buf);
			free(filename);
			return -1;
		}

		if (fwrite(buf, 1, bytes_to_write, fd) != bytes_to_write)
		{
			fprintf(stderr, "Error: fwrite failed writing to %s\n", filename);
			fclose(fd);
			free(buf);
			free(filename);
			return -1;
		}

		bytes_written += bytes_to_write;
		blk_offset += blocks_to_req;
	}

	fclose(fd);
	free(buf);
	free(filename);
	return 0;
}

static int bluescsi_listdevices(int dev, char **outbuf)
{
	char cmd[10] = {BLUESCSI_TOOLBOX_MODE_DEVICES, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	char buf[8];
	*outbuf = NULL;

	memset(buf, 0, sizeof(buf));
	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)buf, sizeof(buf)) != 0)
	{
		fprintf (stderr, "Error: BlueSCSI listdevices failed - %s\n", strerror(errno));
		return -1;
	}
	*outbuf = (char *)calloc(sizeof(buf), sizeof(char));
	if (*outbuf) {
		memcpy(*outbuf, buf, sizeof(buf));
		return 0;
	}
	else
		return -1;
}

static int bluescsi_check_vendor_page(int dev)
{
	static const unsigned char BlueSCSIVendorPage[] = {
		0x31, /* Page code */
		42,   /* Page length */
		'B','l','u','e','S','C','S','I',' ','i','s',' ','t','h','e',' ','B','E','S','T',' ',
		'S','T','O','L','E','N',' ','F','R','O','M',' ','B','L','U','E','S','C','S','I',0x00
	};

	unsigned char cmd[6];
	unsigned char buf[64];
	unsigned char bdl;
	unsigned char returned_page_code;
	int page_offset;

	/* MODE SENSE (6) CDB: Opcode 0x1A, requesting Page 0x31 */
	cmd[0] = 0x1A; /* MODE SENSE (6) */
	cmd[1] = 0x08; /* DBD = 1 (Disable Block Descriptors) */
	cmd[2] = 0x31; /* Page code 0x31 */
	cmd[3] = 0x00; /* Subpage code */
	cmd[4] = 4 + sizeof(BlueSCSIVendorPage); /* Allocation length: header and page */
	cmd[5] = 0x00; /* Control */

	memset(buf, 0, sizeof(buf));
	
	if (verbose)
		fprintf(stdout, "Fetching BlueSCSI vendor page\n");
	if (scsi_send_command(dev, cmd, sizeof(cmd), buf, cmd[4]) != 0)
	{
		if (verbose)
			fprintf(stderr, "Error: MODE SENSE (6) command failed - %s\n", strerror(errno));
		return 1;
	}

	/* MODE SENSE (6) header is 4 bytes: [0]=length, [1]=medium type, [2]=dev param, [3]=BDL */
	bdl = buf[3];
	page_offset = 4 + bdl;

	/* Ensure response length contains the full expected page */
	if (page_offset + (int)sizeof(BlueSCSIVendorPage) > (int)sizeof(buf))
	{
		if (verbose)
			fprintf(stderr, "Error: MODE SENSE response too short for vendor page 0x31\n");
		return 1;
	}

	/* Mask out bit 7 (PS - Parameters Savable bit) on returned page code byte */
	returned_page_code = buf[page_offset] & 0x3F;

	if (returned_page_code != BlueSCSIVendorPage[0] ||
	    memcmp(&buf[page_offset + 1], &BlueSCSIVendorPage[1], sizeof(BlueSCSIVendorPage) - 1) != 0)
	{
		if (verbose)
			fprintf(stderr, "Error: Vendor page 0x31 data mismatch\n");
		return 1;
	}
	
	if (verbose)
		fprintf(stdout, "Vendor page: %.*s\n", 41, (char *)&buf[page_offset + 2]);
	return 0;
}

static int bluescsi_inquiry(int dev, int print)
{
	char cmd[] ={SCSI_INQUIRY, 0, 0, 0, sizeof(scsi_inquiry), 0};	
	char buf[sizeof(scsi_inquiry)];
	const char *BlueSCSI_vendor_id = "BLUESCSI";
	scsi_inquiry inq;
	int i;
	char* dev_flags;
	int additional_len;
	int total_len;
	int toolbox_api_version;
	unsigned char dev_map[8];
	unsigned char api_ver;
	unsigned char caps;

	memset(buf, 0, sizeof(buf));
	if (verbose)
		fprintf(stdout, "Sending SCSI Inquiry command\n");
	if (scsi_send_command(dev, (unsigned char *)cmd, sizeof(cmd), (unsigned char *)buf, sizeof(buf)) != 0)
	{
		fprintf (stderr, "Error: inquiry command failed - %s\n", strerror(errno));
		return 1;
	}

	memset (&inq, 0, sizeof(scsi_inquiry));
	memcpy (&inq.version, &buf[2], 1);
	memcpy (&inq.vendor_id, &buf[8], sizeof(inq.vendor_id) - 1);
	inq.vendor_id[8] = '\0';
	memcpy (&inq.product_id, &buf[16], sizeof(inq.product_id) - 1);
	inq.product_id[16] = '\0';
	memcpy (&inq.product_rev, &buf[32], sizeof(inq.product_rev) - 1);
	inq.product_rev[4] = '\0';
	
	if (verbose || print)
	{
		fprintf (stdout, "SCSI version: %i\n", inq.version);
		fprintf (stdout, "vendor_id: %s \nproduct_id: %s\n", inq.vendor_id, inq.product_id);
		fprintf (stdout, "product_rev: %s\n", inq.product_rev);
	}
	
	/* The vendor page identifies a BlueSCSI with the toolbox enabled. The
	 * vendor id does not: it can be set in bluescsi.ini, so that the host
	 * sees a disk it knows. No vendor command before this check. */
	if (bluescsi_check_vendor_page(dev) != 0)
	{
		fprintf (stderr, "Error: didn't find BlueSCSI vendor page (no BlueSCSI, or EnableToolbox = 0)\n");
		return 1;
	}
	if (strstr (inq.vendor_id, BlueSCSI_vendor_id) == NULL && verbose)
		fprintf (stdout, "BlueSCSI with configured vendor_id: %s\n", inq.vendor_id);
	if (verbose || print)
		fprintf (stdout, "debug mode: %i\n", bluescsi_getdebug(dev));

	additional_len = buf[4];
	total_len = additional_len + 5;

	fixed_list = total_len <= 36;	/* toolbox version byte not counted in the length */
	if (fixed_list) {
		if (verbose)
			fprintf(stdout, "Firmware before v2024.10: no Toolbox API version\n");
	} else if (total_len <= (int)sizeof(buf)) {
		toolbox_api_version = buf[total_len - 1];
		if (verbose)
			fprintf(stdout, "Toolbox API version: %u\n", toolbox_api_version);

		if (verbose && toolbox_api_version < BLUESCSI_TOOLBOX_API_VER) {
			fprintf(stdout, "Note: Toolbox API version %u older than %u\n", toolbox_api_version, BLUESCSI_TOOLBOX_API_VER);
		}
	} else {
		fprintf(stdout, "Toolbox API version: not available (length mismatch)\n");
		return 1;
	}

	/* Use Metadata subcommand 0x00 to list devices */
	if (fixed_list)
		memset(device_list, 0, sizeof(device_list));
	else if (bluescsi_metadata_list_devices(dev, dev_map) == 0) {
		if (verbose)
			fprintf (stdout, "Device flags (Metadata 0xD9:00): ");
		for (i = 0; i < 8; i++)
		{
			device_list[i] = dev_map[i];
			if (verbose)
				fprintf (stdout,"%02x ", dev_map[i]);
		}
		if (verbose)
			fprintf(stdout, "\n");
	}
	else if (bluescsi_listdevices(dev, &dev_flags) == 0) {
		/* Fallback to legacy device list command if metadata 0xD9:00 fails */
		if (verbose)
			fprintf (stdout, "Device flags (Legacy): ");
		for (i = 0; i < 8; i++)
		{
			device_list[i] = dev_flags[i];
			if (verbose)
				fprintf (stdout,"%02x ", (unsigned char) dev_flags[i]);
		}
		if (verbose)
			fprintf(stdout, "\n");
		free(dev_flags);
	}
	else {
		fprintf (stderr, "Failed to fetch device flags: %s\n", strerror(errno));
		return 1;
	}

	/* Fetch Capabilities via Metadata 0xD9:01 */
	caps = 0;
	if (!fixed_list)
		bluescsi_metadata_get_capabilities(dev, &api_ver, &caps);
	toolbox_caps = caps;
	inquiry_type = buf[0] & 0x1f;

	return 0;
}

static int do_drive(char *path, int mode, int verbose, int cd_img, int file, char *outdir)
{
	int dev;
	int dev_scsi_id;
	int readonly = 0;
	int rc = 0;
	
	if (mode == MODE_CD || cd_img != NOT_ACTIVE)
		readonly = 1;

	dev = scsi_open(path, readonly);
	if (dev < 0) {
		if (!readonly)
		{
			fprintf (stderr, "Error opening device for read/write, trying to open readonly\n");
			dev = scsi_open(path, 1);
		}
		if (dev < 0) {
			fprintf(stderr, "ERROR: Cannot open device: %s\nTry running again as root\n", strerror(errno));
			exit(1);
		}
	}

	/* -i prints the result of this first inquiry. A second call would send
	 * all commands twice and, with -v, print everything twice. */
	if (bluescsi_inquiry (dev, mode == MODE_INQUIRY ? PRINT_ON : PRINT_OFF) != 0)
	{
		fprintf (stderr, "Didn't find a BlueSCSI device at %s\n", path);
		scsi_close (dev);
		exit(1);
	}
	
	if ((dev_scsi_id = path_to_devnum(path)) < 0)
	{
		fprintf (stderr, "Failed to get dev_scsi_id from path_to_devnum\n");
		scsi_close(dev);
		exit(1);
	}
	if (fixed_list && dev_scsi_id <= 7 && inquiry_type == 0x05)
		device_list[dev_scsi_id] = TYPE_CD;
	if (dev_scsi_id > 7 && (mode == MODE_CD || cd_img != NOT_ACTIVE))
	{
		fprintf (stderr, "The device list covers SCSI ID 0 to 7 only\n");
		scsi_close(dev);
		exit(1);
	}

	if (mode == MODE_CD)
	{
		if (device_list[dev_scsi_id] != TYPE_CD)
		{
			fprintf (stderr, "Tried to list CDs, but an emulated CD drive wasn't detected\n");
			scsi_close(dev);
			exit(1);
		}
		else
			rc = bluescsi_listcds(dev) < 0;
	}
	else if (mode == MODE_INQUIRY)
		rc = 0;		/* already printed above */
	else if (mode == MODE_DEBUG)
		rc = bluescsi_setdebug(dev, file);
	else if (mode == MODE_SHARED)
		rc = bluescsi_listfiles(dev, PRINT_ON);
	else if (mode == MODE_PUT)
		rc = bluescsi_sendfile (dev, outdir);
	else if (mode == MODE_GET_WDIR)
		bluescsi_print_wdir(dev);
	else if (mode == MODE_SET_WDIR)
		rc = bluescsi_set_wdir(dev, outdir);
	else if (mode == MODE_REMOVE_FILE)
		rc = bluescsi_remove_file(dev, file);
	else if (mode == MODE_GET_LOG)
		rc = bluescsi_get_log(dev, outdir);
	else if (file != NOT_ACTIVE)
		rc = bluescsi_getfile (dev, file, outdir);
	else if (cd_img != NOT_ACTIVE)
	{
		if (device_list[dev_scsi_id] != TYPE_CD)
		{
			fprintf (stderr, "Device doesn't seem to be a CD drive? Detected type %i on SCSI ID %i\n", device_list[dev_scsi_id], dev_scsi_id);
			rc = 1;
		}
		else
			rc = bluescsi_setnextcd(dev, cd_img);
	}
	
	scsi_close(dev);
	return rc != 0;
}

static void usage(void)
{
	fprintf(stderr, "\nUsage:   bstoolbox <device> [options]\n\n");
#if defined(OS_IRIX)
	fprintf(stderr, "example: bstoolbox /dev/scsi/sc0d1l0 -s\n\n");
#elif defined(OS_LINUX)
	fprintf(stderr, "example: bstoolbox /dev/sg2 -s\n\n");
#endif
	fprintf(stderr, "Options:\n");
	fprintf(stderr, "\t-h      : display this help message and exit\n");
	fprintf(stderr, "\t-v      : be verbose\n");
	fprintf(stderr, "\t-i      : interrogate BlueSCSI and return version\n");
	fprintf(stderr, "\t-l      : list available CDs\n");
	fprintf(stderr, "\t-s      : List /shared directory\n");
	fprintf(stderr, "\t-c num  : change to CD number (1, 2, etc)\n");
	fprintf(stderr, "\t-g num  : get file from shared directory (1, 2, etc)\n");
	fprintf(stderr, "\t-p file : put file to shared directory\n");
	fprintf(stderr, "\t-o dir  : set output directory, defaults to current\n");
	fprintf(stderr, "\t-w      : get current working directory\n");
	fprintf(stderr, "\t-W dir  : set working directory\n");
	fprintf(stderr, "\t-D num  : remove file by number from working directory\n");
	fprintf(stderr, "\t-L      : Show BlueSCSI log\n");
	fprintf(stderr, "\t-d num  : set debug mode (0 = off, 1 - on)\n");
	fprintf(stderr, "\n\nPlease make sure you run the program as root.\n");
}

int main(int argc, char *argv[])
{
	int c, cdimg = NOT_ACTIVE, mode = 0, file = NOT_ACTIVE;
	char outdir[1024];
	char *device_path;
	int rc;

	memset(outdir, 0, sizeof(outdir));

	/* Ensure at least the device path is provided */
	if (argc < 2 || argv[1][0] == '-') {
		fprintf(stderr, "Error: No device path specified as first argument.\n");
		usage();
		return 1;
	}

	device_path = argv[1];

	/* Start parsing options from argv[2] onwards */
	optind = 2;
	while ((c = getopt(argc, argv, "hvlsic:d:D:g:o:p:wW:L")) != -1) switch (c) {
		case 'c':
			cdimg = atoi(optarg);
			break;
		case 'g':
			file = atoi(optarg);
			break;
		case 'o':
			strncpy(outdir, optarg, sizeof(outdir) - 1);
			break;
		case 'p':
			strncpy(outdir, optarg, sizeof(outdir) - 1);
			mode = MODE_PUT;
			break;
		case 'l':
			mode = MODE_CD;
			break;
		case 's':
			mode = MODE_SHARED;
			break;
		case 'i':
			mode = MODE_INQUIRY;
			break;
		case 'd':
			mode = MODE_DEBUG;
			file = atoi(optarg);
			break;
		case 'D':
			mode = MODE_REMOVE_FILE;
			file = atoi(optarg);
			break;
		case 'w':
			mode = MODE_GET_WDIR;
			break;
		case 'W':
			mode = MODE_SET_WDIR;
			strncpy(outdir, optarg, sizeof(outdir) - 1);
			break;
		case 'L':
			mode = MODE_GET_LOG;
			break;
		case 'v':
			verbose = 1;
			break;
		case 'h':
		default:
			usage();
			return 1;
	}

	if (cdimg != -1)
		mediad_stop ();

	rc = do_drive(device_path, mode, verbose, cdimg, file, outdir);
	
	if (cdimg != -1)
		mediad_start ();
	
	return rc;
}
