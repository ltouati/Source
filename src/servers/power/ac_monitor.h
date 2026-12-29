/*
 * Copyright 2005-2013, Haiku, Inc.
 * Distributed under the terms of the MIT license.
 *
 * Authors:
 *		Nathan Whitehorn
 */
#ifndef _AC_MONITOR_H
#define _AC_MONITOR_H


#include "power_monitor.h"


class LidMonitor;


class ACMonitor : public PowerMonitor {
public:
								ACMonitor(LidMonitor* lidMonitor = NULL);
	virtual	 					~ACMonitor();

	virtual	void				HandleEvent(int fd);

	virtual	const std::set<int>&
								FDs() const { return fFDs; }

			void				ApplySchedulerMode();
			bool				HasStatus() const { return fHasStatus; }
			bool				IsOnline() const { return fACOnline; }

private:
			std::set<int>		fFDs;
			LidMonitor*			fLidMonitor;
			bool				fACOnline;
			bool				fHasStatus;
};


#endif // _AC_MONITOR_H
