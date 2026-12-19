#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify band-grouped channel scan order, preferred-channel promotion, and
active-vs-passive default maxdwell handling in freebsd_wlan."""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[5])

sta_source = (root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_scan_sta.c').read_text()
sta_start = sta_source.index('static int\nscanlist_is_5ghz(')
sta_end = sta_source.index('/*\n * Start a station-mode scan', sta_start)
sta_code = sta_source[sta_start:sta_end]

sw_source = (root / 'src/libs/compat/freebsd_wlan/net80211/ieee80211_scan_sw.c').read_text()
assert 'ISCAN_DEFAULT_MAXDWELL' in sw_source
dwell_start = sw_source.index('\tmaxdwell = ss->ss_maxdwell;')
dwell_end = sw_source.index('\t/*\n\t * Watch for truncation', dwell_start)
dwell_snippet = sw_source[dwell_start:dwell_end]

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define __HAIKU__ 1
#define IEEE80211_SCAN_MAX 256
#define IEEE80211_CHAN_ANYC ((struct ieee80211_channel *)0xffff)
#define IEEE80211_CHAN_5GHZ 0x00000100
#define IEEE80211_CHAN_PASSIVE 0x00000200
#define IEEE80211_CHAN_DFS 0x00010000
#define IEEE80211_IS_CHAN_5GHZ(c) (((c)->ic_flags & IEEE80211_CHAN_5GHZ) != 0)
#define IEEE80211_SCAN_ACTIVE 0x0002
#define ISCAN_DEFAULT_MAXDWELL 0x0040

enum ieee80211_phymode {
	IEEE80211_MODE_AUTO = 0,
	IEEE80211_MODE_11A,
	IEEE80211_MODE_11B,
	IEEE80211_MODE_11G,
	IEEE80211_MODE_TURBO_A,
	IEEE80211_MODE_TURBO_G,
	IEEE80211_MODE_STURBO_A,
	IEEE80211_MODE_11NA,
	IEEE80211_MODE_11NG,
	IEEE80211_MODE_VHT_5GHZ,
	IEEE80211_MODE_VHT_2GHZ,
};

struct ieee80211_channel {
	uint16_t ic_freq;
	uint32_t ic_flags;
};

struct scanlist {
	uint16_t mode;
	uint16_t count;
	const uint16_t *list;
};

struct ieee80211_scan_state {
	struct ieee80211_channel *ss_chans[IEEE80211_SCAN_MAX];
	int ss_last;
	int ss_flags;
	unsigned long ss_mindwell;
	unsigned long ss_maxdwell;
};

struct scan_state {
	struct ieee80211_scan_state base;
	unsigned ss_iflags;
};

struct ieee80211com {
	struct ieee80211_channel ic_channels[64];
	int ic_nchans;
	struct ieee80211_channel *ic_bsschan;
	struct ieee80211_channel *ic_curchan;
};

struct ieee80211vap {
	struct ieee80211com *iv_ic;
	enum ieee80211_phymode iv_des_mode;
	int iv_flags;
	uint16_t iv_scan_hint_freq;
};

static unsigned long
msecs_to_ticks(unsigned long ms)
{
	return ms;
}

static void
add_channels(struct ieee80211vap *vap, struct ieee80211_scan_state *ss,
	enum ieee80211_phymode mode, const uint16_t freq[], int nfreq)
{
	struct ieee80211com *ic = vap->iv_ic;
	(void)mode;
	for (int i = 0; i < nfreq; i++) {
		if (ss->ss_last >= IEEE80211_SCAN_MAX)
			break;
		for (int j = 0; j < ic->ic_nchans; j++) {
			if (ic->ic_channels[j].ic_freq == freq[i]) {
				ss->ss_chans[ss->ss_last++] = &ic->ic_channels[j];
				break;
			}
		}
	}
}

static int
checktable(const struct scanlist *scan, const struct ieee80211_channel *c)
{
	for (; scan->list != NULL; scan++) {
		for (int i = 0; i < scan->count; i++) {
			if (scan->list[i] == c->ic_freq)
				return 1;
		}
	}
	return 0;
}

static void
sweepchannels(struct ieee80211_scan_state *ss, struct ieee80211vap *vap,
	const struct scanlist table[])
{
	struct ieee80211com *ic = vap->iv_ic;
	for (int i = 0; i < ic->ic_nchans; i++) {
		if (ss->ss_last >= IEEE80211_SCAN_MAX)
			break;
		if (!checktable(table, &ic->ic_channels[i]))
			ss->ss_chans[ss->ss_last++] = &ic->ic_channels[i];
	}
}
'''

checks = f'''
static unsigned long
compute_dwell(unsigned iflags, int ss_flags, uint32_t chan_flags,
	unsigned long mindwell, unsigned long ss_maxdwell)
{{
	struct scan_state st;
	struct ieee80211_scan_state *ss = &st.base;
	struct scan_state *ss_priv = &st;
	struct ieee80211_channel c;
	struct ieee80211_channel *chan = &c;
	unsigned long maxdwell;

	memset(&st, 0, sizeof(st));
	st.ss_iflags = iflags;
	ss->ss_flags = ss_flags;
	ss->ss_mindwell = mindwell;
	ss->ss_maxdwell = ss_maxdwell;
	c.ic_freq = 5200;
	c.ic_flags = chan_flags;
{dwell_snippet}
	return maxdwell;
}}

static void
populate_dualband_ic(struct ieee80211com *ic)
{{
	static const uint16_t freqs_2g[] = {{
		2412, 2417, 2422, 2427, 2432, 2437, 2442,
		2447, 2452, 2457, 2462, 2467, 2472
	}};
	static const uint16_t freqs_5g[] = {{
		5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
		5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640,
		5660, 5680, 5700, 5720, 5745, 5765, 5785, 5805, 5825
	}};
	memset(ic, 0, sizeof(*ic));
	for (size_t i = 0; i < sizeof(freqs_2g) / sizeof(freqs_2g[0]); i++) {{
		ic->ic_channels[ic->ic_nchans].ic_freq = freqs_2g[i];
		ic->ic_channels[ic->ic_nchans].ic_flags = 0;
		ic->ic_nchans++;
	}}
	for (size_t i = 0; i < sizeof(freqs_5g) / sizeof(freqs_5g[0]); i++) {{
		ic->ic_channels[ic->ic_nchans].ic_freq = freqs_5g[i];
		ic->ic_channels[ic->ic_nchans].ic_flags = IEEE80211_CHAN_5GHZ;
		ic->ic_nchans++;
	}}
}}

static int
count_band_switches(const struct ieee80211_scan_state *ss)
{{
	int switches = 0;
	for (int i = 1; i < ss->ss_last; i++) {{
		if (IEEE80211_IS_CHAN_5GHZ(ss->ss_chans[i]) !=
		    IEEE80211_IS_CHAN_5GHZ(ss->ss_chans[i - 1]))
			switches++;
	}}
	return switches;
}}

static void
assert_unique_all(const struct ieee80211_scan_state *ss, int expected)
{{
	assert(ss->ss_last == expected);
	for (int i = 0; i < ss->ss_last; i++) {{
		for (int j = i + 1; j < ss->ss_last; j++)
			assert(ss->ss_chans[i]->ic_freq != ss->ss_chans[j]->ic_freq);
	}}
}}

int
main(void)
{{
	struct ieee80211com ic;
	struct ieee80211vap vap;
	struct ieee80211_scan_state ss;
	struct ieee80211_channel vht80_ch40 = {{ 5200, IEEE80211_CHAN_5GHZ }};
	struct ieee80211_channel ch6_2g = {{ 2437, 0 }};
	struct ieee80211_channel ch149_5g = {{ 5745, IEEE80211_CHAN_5GHZ }};

	populate_dualband_ic(&ic);
	memset(&vap, 0, sizeof(vap));
	vap.iv_ic = &ic;
	vap.iv_des_mode = IEEE80211_MODE_AUTO;

	/* 1. Preferred 5 GHz BSS channel (ch40 VHT80) comes first, 1 band switch */
	ic.ic_bsschan = &vht80_ch40;
	ic.ic_curchan = &vht80_ch40;
	makescanlist(&ss, &vap, staScanTable);
	assert_unique_all(&ss, ic.ic_nchans);
	assert(ss.ss_chans[0]->ic_freq == 5200);
	assert(count_band_switches(&ss) == 1);
	/* Non-DFS UNII-1/UNII-3 (36, 44, 48, 149..165) precede DFS 52..64 */
	assert(ss.ss_chans[1]->ic_freq == 5180);
	assert(ss.ss_chans[2]->ic_freq == 5220);
	assert(ss.ss_chans[3]->ic_freq == 5240);
	assert(ss.ss_chans[4]->ic_freq == 5745);

	/* 2. Preferred 2.4 GHz channel (ch6) comes first, 1 band switch */
	ic.ic_bsschan = &ch6_2g;
	ic.ic_curchan = &ch6_2g;
	makescanlist(&ss, &vap, staScanTable);
	assert_unique_all(&ss, ic.ic_nchans);
	assert(ss.ss_chans[0]->ic_freq == 2437);
	assert(count_band_switches(&ss) == 1);

	/* 3. Fallback to ic_curchan when ic_bsschan is ANYC */
	ic.ic_bsschan = IEEE80211_CHAN_ANYC;
	ic.ic_curchan = &ch149_5g;
	makescanlist(&ss, &vap, staScanTable);
	assert_unique_all(&ss, ic.ic_nchans);
	assert(ss.ss_chans[0]->ic_freq == 5745);
	assert(count_band_switches(&ss) == 1);

	/* 4. Both ANYC -> 2.4 GHz then 5 GHz, 1 band switch */
	ic.ic_bsschan = IEEE80211_CHAN_ANYC;
	ic.ic_curchan = IEEE80211_CHAN_ANYC;
	vap.iv_scan_hint_freq = 0;
	makescanlist(&ss, &vap, staScanTable);
	assert_unique_all(&ss, ic.ic_nchans);
	assert(ss.ss_chans[0]->ic_freq == 2412);
	assert(count_band_switches(&ss) == 1);

	/* 4b. Boot hint frequency overrides cold-boot 2.4 GHz ic_curchan */
	ic.ic_bsschan = IEEE80211_CHAN_ANYC;
	ic.ic_curchan = &ch6_2g;
	vap.iv_scan_hint_freq = 5200;
	makescanlist(&ss, &vap, staScanTable);
	assert_unique_all(&ss, ic.ic_nchans);
	assert(ss.ss_chans[0]->ic_freq == 5200);
	assert(count_band_switches(&ss) == 1);
	vap.iv_scan_hint_freq = 0;

	/* 5. Active vs passive/DFS/custom maxdwell */
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, IEEE80211_SCAN_ACTIVE,
	    IEEE80211_CHAN_5GHZ, 20, 200) == 60);
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, IEEE80211_SCAN_ACTIVE,
	    IEEE80211_CHAN_5GHZ | IEEE80211_CHAN_PASSIVE, 20, 200) == 200);
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, IEEE80211_SCAN_ACTIVE,
	    IEEE80211_CHAN_5GHZ | IEEE80211_CHAN_DFS, 20, 200) == 200);
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, 0,
	    IEEE80211_CHAN_5GHZ, 20, 200) == 200);
	assert(compute_dwell(0, IEEE80211_SCAN_ACTIVE,
	    IEEE80211_CHAN_5GHZ, 20, 200) == 200);
	assert(compute_dwell(ISCAN_DEFAULT_MAXDWELL, IEEE80211_SCAN_ACTIVE,
	    IEEE80211_CHAN_5GHZ, 90, 200) == 90);

	puts("PASS band-grouped scan order and active maxdwell");
	return 0;
}}
'''

with tempfile.TemporaryDirectory() as directory:
    c = Path(directory) / 'scan_order_dwell.c'
    c.write_text(fixture + sta_code + checks)
    exe = c.with_suffix('')
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Werror',
        '-Wno-unused-function', '-fsanitize=address,undefined', str(c), '-o',
        str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
