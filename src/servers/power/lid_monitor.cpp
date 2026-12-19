/*
 * Copyright 2013, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2005, Nathan Whitehorn.
 * Copyright 2026, Andrea Bernardi
 *
 * Distributed under the terms of the MIT License.
 */


#include "lid_monitor.h"

#include <Accelerant.h>
#include <add-ons/network_settings/NetworkSettings.h>
#include <FindDirectory.h>
#include <NetworkAddress.h>
#include <NetworkDevice.h>
#include <NetworkInterface.h>
#include <NetworkRoster.h>
#include <OS.h>
#include <Path.h>
#include <Screen.h>
#include <Server.h>

#include <dirent.h>
#include <driver_settings.h>
#include <fcntl.h>
#include <net/if.h>
#include <scheduler.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>


static bool
signal_gpu_microvm_power(bool suspend)
{
	int fd = open("/var/run/gpu_microvm.pid", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return false;

	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0
		|| st.st_size <= 0 || st.st_size > 32) {
		close(fd);
		return false;
	}

	char buf[33];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';

	char* end = NULL;
	long pid = strtol(buf, &end, 10);
	if (end == buf || pid <= 1)
		return false;

	team_info info;
	if (get_team_info((team_id)pid, &info) != B_OK
		|| strstr(info.args, "gpu_microvm") == NULL) {
		return false;
	}

	int sig = suspend ? SIGUSR1 : SIGUSR2;
	if (kill((pid_t)pid, sig) != 0)
		return false;

	syslog(LOG_INFO, "power_daemon: signaled gpu_microvm (pid %ld) %s\n",
		pid, suspend ? "SUSPEND" : "RESUME");
	return true;
}


static bool
is_saved_rejoinable_network(const wireless_network& network, BString& outName)
{
	size_t length = strnlen(network.name, sizeof(network.name));
	if (length == 0)
		return false;

	BString name(network.name, length);
	BNetworkKit::BNetworkSettings settings;
	BMessage saved;
	if (settings.GetNetwork(name.String(), saved) != B_OK)
		return false;

	if (network.authentication_mode > B_NETWORK_AUTHENTICATION_NONE
		&& !saved.HasUInt32("authentication_mode")
		&& !saved.HasString("password")) {
		return false;
	}

	outName = name;
	return true;
}


static void
leave_wireless_network(BNetworkDevice& device)
{
	BNetworkAddress address;
	uint32 cookie = 0;
	if (device.GetNextAssociatedNetwork(cookie, address) == B_OK)
		device.LeaveNetwork(address);
	else
		device.LeaveNetwork("");

	// Give wpa_supplicant and net80211 a brief moment to send MLME deauth
	// and drop link before clearing IFF_UP so no stale association or
	// delayed link-down event leaks into the next lid-open reconnect.
	for (int32 attempt = 0; attempt < 10 && device.HasLink(); attempt++)
		snooze(20000);
}


/*!	Switches the screen on or off. The daemon starts without a connection to
	the app_server, which may not run yet then: it connects the first time.
*/
static void
set_screen_power(bool on)
{
	BServer* server = dynamic_cast<BServer*>(be_app);
	if (server == NULL || server->InitGUIContext() != B_OK)
		return;

	BScreen screen(B_MAIN_SCREEN_ID);
	if (screen.IsValid())
		screen.SetDPMS(on ? B_DPMS_ON : B_DPMS_OFF);
}


static bool
enter_clamshell_mode()
{
	BServer* server = dynamic_cast<BServer*>(be_app);
	if (server == NULL || server->InitGUIContext() != B_OK)
		return false;

	BScreen screen(B_MAIN_SCREEN_ID);
	if (!screen.IsValid())
		return false;
	if ((screen.DPMSCapabilites() & B_DPMS_REDUCED_ON) == 0)
		return false;

	return screen.SetDPMS(B_DPMS_REDUCED_ON) == B_OK;
}


// Each lid driver publishes power/<name>_lid/0 (acpi_lid for ACPI): one
// byte, 0 while the lid is closed, readable when it changed
static const char* const kPowerDevices = "/dev/power";


LidMonitor::LidMonitor()
	:
	fClosed(false),
	fClamshell(false),
	fLowPower(true),
	fDisableWifi(false),
	fSchedulerMode(-1)
{
	DIR* dir = opendir(kPowerDevices);
	if (dir != NULL) {
		dirent* entry;
		while ((entry = readdir(dir)) != NULL) {
			size_t length = strlen(entry->d_name);
			if (length < 4 || strcmp(entry->d_name + length - 4, "_lid") != 0)
				continue;
			BString path;
			path.SetToFormat("%s/%s/0", kPowerDevices, entry->d_name);
			int fd = open(path.String(), O_RDONLY);
			if (fd >= 0)
				fFDs.insert(fd);
		}
		closedir(dir);
	}

	_LoadSettings();
}


void
LidMonitor::_LoadSettings()
{
	// "lid_closed_low_power false" in ~/config/settings/power_daemon keeps
	// everything running while the lid is closed.
	// "lid_closed_disable_wifi true" disconnects and takes down wireless
	// interfaces while the lid is closed; the default (false) keeps Wi-Fi
	// associated for instant reconnect on lid open.
	fLowPower = true;
	fDisableWifi = false;

	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) == B_OK
		&& path.Append("power_daemon") == B_OK) {
		void* settings = load_driver_settings(path.Path());
		if (settings != NULL) {
			fLowPower = get_driver_boolean_parameter(settings,
				"lid_closed_low_power", true, true);
			fDisableWifi = get_driver_boolean_parameter(settings,
				"lid_closed_disable_wifi", false, true);
			unload_driver_settings(settings);
		}
	}
}


LidMonitor::~LidMonitor()
{
	if (fClosed)
		_LidOpened();

	for (std::set<int>::iterator it = fFDs.begin(); it != fFDs.end(); ++it)
		close(*it);
}


void
LidMonitor::HandleEvent(int fd)
{
	uint8 status;
	if (read(fd, &status, 1) != 1)
		return;

	// 0 when the lid is closed, as ACPI's _LID
	bool closed = status == 0;
	if (closed == fClosed)
		return;
	fClosed = closed;

	syslog(LOG_INFO, "power_daemon: lid %s\n", closed ? "closed" : "open");
	if (closed)
		_LoadSettings();
	if (!fLowPower)
		return;

	if (closed)
		_LidClosed();
	else
		_LidOpened();
}


/*!	While the lid is closed, nobody looks at the screen or types: the screen
	is switched off (DPMS, which also cuts the panel where the driver can),
	the scheduler saves power, and wireless interfaces are optionally taken
	down when lid_closed_disable_wifi is enabled.
*/
void
LidMonitor::_LidClosed()
{
	if (enter_clamshell_mode()) {
		fClamshell = true;
		syslog(LOG_INFO, "power_daemon: lid closed: clamshell mode "
			"(internal panel off, external display and wireless active)\n");
		return;
	}

	fClamshell = false;
	set_screen_power(false);
	(void)signal_gpu_microvm_power(true);

	fSchedulerMode = get_scheduler_mode();
	set_scheduler_mode(SCHEDULER_MODE_POWER_SAVING);

	fInterfacesDown.clear();
	if (fDisableWifi) {
		BNetworkRoster& roster = BNetworkRoster::Default();
		BNetworkInterface interface;
		uint32 cookie = 0;
		while (roster.GetNextInterface(&cookie, interface) == B_OK) {
			int32 flags = interface.Flags();
			if ((flags & IFF_UP) == 0 || (flags & IFF_LOOPBACK) != 0)
				continue;
			BNetworkDevice device(interface.Name());
			if (!device.IsWireless())
				continue;

			DownInterface saved;
			saved.interfaceName = interface.Name();
			wireless_network network;
			uint32 networkCookie = 0;
			if (device.GetNextAssociatedNetwork(networkCookie, network) == B_OK)
				is_saved_rejoinable_network(network, saved.networkName);

			leave_wireless_network(device);
			if (interface.SetFlags(flags
					& ~(IFF_UP | IFF_AUTO_CONFIGURED | IFF_CONFIGURING))
					== B_OK) {
				fInterfacesDown.push_back(saved);
			}
		}
	}

	syslog(LOG_INFO, "power_daemon: lid closed: screen off, power saving, "
		"%" B_PRIuSIZE " wireless interfaces down\n", fInterfacesDown.size());
}


void
LidMonitor::_LidOpened()
{
	if (fClamshell) {
		fClamshell = false;
		set_screen_power(true);
		return;
	}

	if (fSchedulerMode >= 0) {
		set_scheduler_mode(fSchedulerMode);
		fSchedulerMode = -1;
	}

	// Bring wireless interfaces back up and trigger an immediate rejoin for
	// remembered saved networks instead of waiting for a full initial scan.
	for (size_t i = 0; i < fInterfacesDown.size(); i++) {
		const DownInterface& saved = fInterfacesDown[i];
		BNetworkInterface interface(saved.interfaceName.String());
		if (interface.AutoConfigure(AF_INET) != B_OK
			|| (interface.Flags() & IFF_UP) == 0) {
			interface.SetFlags(interface.Flags() | IFF_UP);
		}
		if (!saved.networkName.IsEmpty()) {
			BNetworkDevice device(saved.interfaceName.String());
			device.JoinNetwork(saved.networkName.String());
		}
	}
	fInterfacesDown.clear();

	// Wake Reverse Venus GPU microVM before turning the screen back on
	if (signal_gpu_microvm_power(false))
		snooze(100000);

	// last, as it waits for the app_server
	set_screen_power(true);
}
