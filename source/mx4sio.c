/*
 * MX4SIO: SD card adapter in Memory Card slot 2
 *
 * The driver is ps2sdk's mx4sio_bd.irx, loaded by ps2_drivers
 * (init_mx4sio_driver), which has the SanDisk fixes (ps2sdk 5217db87, edf475f4).
 * ps2_drivers doesn't load it on PCSX2, which doesn't emulate the adapter.
 *
 * mx4sio_bd.irx is a BDM block device driver, like
 * usbmass_bd: the SD card is mounted by bdmfs_fatfs (loaded at start-up, with
 * the USB stack) as one more "massN:" unit. bdmfs_fatfs only
 * registers "mass" (no "mx4sio:" device), numbered in connection order, so the
 * SD card's unit is found by asking each one for its block device driver name
 * ("sdc"), or, if that query isn't answered, as the unit that showed up after
 * the driver was loaded.
 *
 * SDL's startup (init_ps2_filesystem_driver) loads every ps2_drivers module,
 * mx4sio_bd included (except on PCSX2), which took slot 2 from a Memory Card
 * there. The app is linked with --wrap=init_mx4sio_driver, so that call
 * does nothing: the driver is only loaded from here.
 *
 * The driver is only loaded when the MX4SIO source is selected:
 *  - by then a USB drive already got "mass0:", so "mass:/" stays the USB drive
 *  - it takes Memory Card slot 2 for good (sio2man transfers to that port are
 *    blocked until the next IOP reset): mc1: disappears while the app runs.
 *    It isn't loaded if a Memory Card answers in slot 2.
 *
 * The driver checks for the card from a low priority IOP thread, once per
 * second: after loading it, wait a few seconds for the card to be mounted.
 */

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <ps2_mx4sio_driver.h>
// The driver name is an ioctl2 on a fileXio handle, which posix calls can't send.
// Only this file's own handles (opened, queried, closed here) use fileXio directly.
#define NEWLIB_PORT_AWARE
#include <fileXio_rpc.h>
#include <usbhdfsd-common.h>

#include "menu.h"
#include "saves.h"
#include "common.h"
#include "mx4sio.h"

#define MX4SIO_DRIVER_NAME	"sdc"
#define MX4SIO_MAX_UNITS	10
#define MX4SIO_WAIT_SECONDS	10

enum mx4sio_state
{
	MX4SIO_NOT_LOADED,
	MX4SIO_LOADED,
	MX4SIO_SLOT2_MEMCARD,	// slot 2 holds a Memory Card: not loaded
	MX4SIO_FAILED,			// the driver didn't load: don't retry
};

static int mx4sio_state = MX4SIO_NOT_LOADED;
static unsigned int units_before = 0;	// "massN:" units mounted before the driver was loaded
static int load_allowed = 0;		// init_mx4sio_driver() only loads the driver for load_driver()

enum MX4SIO_INIT_STATUS __real_init_mx4sio_driver(bool init_dependencies);

// Every init_mx4sio_driver() call (SDL's startup too) comes here: see the top of this file
enum MX4SIO_INIT_STATUS __wrap_init_mx4sio_driver(bool init_dependencies)
{
	if (!load_allowed)
		return MX4SIO_INIT_STATUS_IRX_NOT_SUPPORTED;

	return __real_init_mx4sio_driver(init_dependencies);
}


/*
 * Mounted "massN:" units (bit N), with their block device driver names
 * ("usb", "sdc"...; empty if the unit doesn't answer the query)
 */
static unsigned int scan_units(char names[MX4SIO_MAX_UNITS][16])
{
	char dev[16];
	unsigned int units = 0;
	int fd;

	for (int i = 0; i < MX4SIO_MAX_UNITS; i++)
	{
		names[i][0] = 0;
		snprintf(dev, sizeof(dev), "mass%d:/", i);
		if ((fd = fileXioDopen(dev)) < 0)
			continue;

		units |= (1 << i);
		memset(names[i], 0, sizeof(names[i]));
		// when the query isn't supported, the buffer holds stale RPC data: ignore it
		if (fileXioIoctl2(fd, USBMASS_IOCTL_GET_DRIVERNAME, NULL, 0, names[i], sizeof(names[i]) - 1) < 0)
			names[i][0] = 0;
		fileXioDclose(fd);
	}

	return units;
}

static void log_units(unsigned int units, char names[MX4SIO_MAX_UNITS][16])
{
	if (!units)
		LOG("MX4SIO: no mass units mounted");

	for (int i = 0; i < MX4SIO_MAX_UNITS; i++)
		if (units & (1 << i))
			LOG("MX4SIO: mass%d: driver '%s'%s", i, names[i], (units_before & (1 << i)) ? "" : " (new)");
}

/*
 * "massN:/" of the SD card, if it's mounted: the unit whose driver is "sdc",
 * or else a unit that showed up after the driver was loaded (if the query
 * isn't answered) and isn't a USB drive plugged in meanwhile
 */
static int find_sd_unit(char* path, size_t len, int log)
{
	char names[MX4SIO_MAX_UNITS][16];
	unsigned int units = scan_units(names);
	int found = -1;

	for (int i = 0; i < MX4SIO_MAX_UNITS && found < 0; i++)
		if ((units & (1 << i)) && strcmp(names[i], MX4SIO_DRIVER_NAME) == 0)
			found = i;

	for (int i = 0; i < MX4SIO_MAX_UNITS && found < 0; i++)
		if ((units & ~units_before & (1 << i)) && strcmp(names[i], "usb") != 0)
			found = i;

	if (log)
		log_units(units, names);

	if (found < 0)
		return 0;

	snprintf(path, len, "mass%d:/", found);
	return 1;
}

static int load_driver(void)
{
	char names[MX4SIO_MAX_UNITS][16];
	int ret;

	// The driver would take over slot 2: keep a Memory Card there usable
	if (dir_exists(MC1_PATH) == SUCCESS)
	{
		LOG("MX4SIO: Memory Card found in slot 2, driver not loaded");
		return MX4SIO_SLOT2_MEMCARD;
	}

	units_before = scan_units(names);
	LOG("MX4SIO: mass units before loading the driver: 0x%x", units_before);

	// sio2man and bdm are already loaded, with the USB stack
	load_allowed = 1;
	ret = init_mx4sio_driver(false);
	load_allowed = 0;

	if (ret != MX4SIO_INIT_STATUS_OK)
	{
		LOG("MX4SIO: failed to load mx4sio_bd (%d)", ret);
		return MX4SIO_FAILED;
	}

	LOG("MX4SIO: driver loaded");
	return MX4SIO_LOADED;
}

int mx4sio_is_loaded(void)
{
	return (mx4sio_state == MX4SIO_LOADED);
}

int mx4sio_get_path(char* path, size_t len)
{
	int own_screen;

	path[0] = 0;

	if (mx4sio_state == MX4SIO_LOADED && find_sd_unit(path, len, 0))
		return 1;

	own_screen = init_loading_screen("Waiting for the MX4SIO SD card...");

	// a Memory Card may have been taken out of slot 2 since: check again
	if (mx4sio_state == MX4SIO_NOT_LOADED || mx4sio_state == MX4SIO_SLOT2_MEMCARD)
		mx4sio_state = load_driver();

	if (mx4sio_state == MX4SIO_LOADED)
	{
		for (int i = 0; i < MX4SIO_WAIT_SECONDS * 2 && !find_sd_unit(path, len, 0); i++)
			usleep(500 * 1000);

		// what was found, to tell why the SD card wasn't (or which unit it is)
		find_sd_unit(path, len, 1);
	}

	if (own_screen)
		stop_loading_screen();

	if (mx4sio_state == MX4SIO_SLOT2_MEMCARD)
	{
		show_message("%s\n%s", _("MX4SIO not available:"), _("there's a Memory Card in slot 2"));
		return 0;
	}

	if (!path[0])
	{
		LOG("MX4SIO: no SD card found");
		show_message(_("No MX4SIO SD card found in slot 2"));
		return 0;
	}

	LOG("MX4SIO: SD card mounted as %s", path);
	return 1;
}
