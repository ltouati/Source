/*
 * Copyright 2005-2026, Haiku, Inc.
 * Distributed under the terms of the MIT license.
 *
 * Authors:
 *		Nathan Whitehorn
 */
#ifndef _LID_MONITOR_H
#define _LID_MONITOR_H


#include <vector>

#include <String.h>

#include "power_monitor.h"


class LidMonitor : public PowerMonitor {
public:
								LidMonitor();
	virtual	 					~LidMonitor();

	virtual	void				HandleEvent(int fd);

	virtual	const std::set<int>&
								FDs() const { return fFDs; }
private:
			struct DownInterface {
				BString			interfaceName;
				BString			networkName;
			};

			void				_LoadSettings();
			void				_LidClosed();
			void				_LidOpened();

			std::set<int>		fFDs;
			bool				fClosed;
			bool				fClamshell;
			bool				fLowPower;
				// what the settings ask for when the lid closes
			bool				fDisableWifi;
				// whether to disconnect and down Wi-Fi while lid is closed
			int32				fSchedulerMode;
				// before the lid closed
			std::vector<DownInterface>
								fInterfacesDown;
				// the wireless interfaces taken down when it closed
};


#endif // _LID_MONITOR_H
