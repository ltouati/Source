#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify sta_has_fresh_match() in ieee80211_scan_sta.c: wildcard NOJOIN scans
match any non-stale cached AP, directed SSID scans require a matching SSID so
hidden networks still trigger active probing, and stale entries are ignored."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[5])

sta_source = (root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_scan_sta.c').read_text()
start = sta_source.index('static int\nsta_has_fresh_match(')
function = sta_source[start:sta_source.index('\n}\n', start) + 3]

sw_source = (root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_scan_sw.c').read_text()
assert 'ISCAN_CACHE_REUSED' in sw_source
assert 'ic->ic_lastscan != 0' in sw_source

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define STA_PURGE_SCANS 2
#define IEEE80211_NWID_LEN 32
#define IEEE80211_SCAN_MAX_SSID 1

struct ieee80211_scan_ssid {
	int len;
	uint8_t ssid[IEEE80211_NWID_LEN];
};

struct ieee80211_scan_entry {
	uint8_t se_ssid[2 + IEEE80211_NWID_LEN];
};

struct sta_entry {
	struct ieee80211_scan_entry base;
	uint8_t se_notseen;
	struct sta_entry *next;
};

struct sta_table {
	struct sta_entry *head;
	int locked;
};

struct ieee80211_scan_state {
	struct sta_table *ss_priv;
	int ss_nssid;
	struct ieee80211_scan_ssid ss_ssid[IEEE80211_SCAN_MAX_SSID];
};

#define IEEE80211_SCAN_TABLE_LOCK(st) do { assert(!(st)->locked); (st)->locked = 1; } while (0)
#define IEEE80211_SCAN_TABLE_UNLOCK(st) do { assert((st)->locked); (st)->locked = 0; } while (0)
#define TAILQ_FOREACH(var, headptr, field) \
	for ((var) = *(headptr); (var) != NULL; (var) = (var)->next)
#define st_entry head

static int
match_ssid(const uint8_t *ie, int nssid, const struct ieee80211_scan_ssid ssids[])
{
	for (int i = 0; i < nssid; i++) {
		if (ie[1] == ssids[i].len && memcmp(ie + 2, ssids[i].ssid, ssids[i].len) == 0)
			return 1;
	}
	return 0;
}
'''

checks = r'''
static void
set_ie_ssid(uint8_t ie[2 + IEEE80211_NWID_LEN], const char *name)
{
	size_t len = strlen(name);
	ie[0] = 0;
	ie[1] = (uint8_t)len;
	memcpy(ie + 2, name, len);
}

int
main(void)
{
	struct sta_table st = { NULL, 0 };
	struct ieee80211_scan_state ss;
	struct sta_entry e1, e2;

	memset(&ss, 0, sizeof(ss));
	memset(&e1, 0, sizeof(e1));
	memset(&e2, 0, sizeof(e2));
	ss.ss_priv = &st;

	/* Empty table -> miss */
	assert(sta_has_fresh_match(&ss) == 0);
	assert(!st.locked);

	/* Stale entry only -> miss */
	set_ie_ssid(e1.base.se_ssid, "WIFI_DES_TOUATI");
	e1.se_notseen = STA_PURGE_SCANS;
	st.head = &e1;
	assert(sta_has_fresh_match(&ss) == 0);
	assert(!st.locked);

	/* Fresh entry with wildcard scan (nssid == 0) -> hit */
	e1.se_notseen = 0;
	assert(sta_has_fresh_match(&ss) == 1);
	assert(!st.locked);

	/* Directed scan for present SSID -> hit */
	ss.ss_nssid = 1;
	ss.ss_ssid[0].len = 15;
	memcpy(ss.ss_ssid[0].ssid, "WIFI_DES_TOUATI", 15);
	assert(sta_has_fresh_match(&ss) == 1);
	assert(!st.locked);

	/* Directed scan for hidden/absent SSID -> miss (forces active probe) */
	ss.ss_ssid[0].len = 10;
	memcpy(ss.ss_ssid[0].ssid, "HiddenCorp", 10);
	assert(sta_has_fresh_match(&ss) == 0);
	assert(!st.locked);

	/* Second fresh entry matches directed SSID -> hit */
	set_ie_ssid(e2.base.se_ssid, "HiddenCorp");
	e2.se_notseen = 0;
	e1.next = &e2;
	assert(sta_has_fresh_match(&ss) == 1);
	assert(!st.locked);

	puts("PASS fresh scan cache match and hidden SSID fallback");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    c = Path(directory) / 'scan_cache_reuse.c'
    c.write_text(fixture + function + checks)
    exe = c.with_suffix('')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
        '-Wno-unused-function', '-fsanitize=address,undefined', str(c), '-o',
        str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
