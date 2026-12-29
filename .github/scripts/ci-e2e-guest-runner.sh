#!/bin/sh
# Copyright 2026, RenkuOS Contributors.
# SPDX-License-Identifier: MIT
#
# Guest-side CI E2E bootstrap hook baked into the RenkuOS CI QEMU image.
# Dormant on normal boots; activates ONLY when a secondary disk volume
# labeled RENKU_E2E containing run-e2e.sh is attached.

set -u

SERIAL_DEV=""
for candidate in /dev/ports/pc_serial1 /dev/ports/serial1 /dev/ports/pc_serial0 /dev/ports/serial0; do
	if [ -c "$candidate" ]; then
		SERIAL_DEV="$candidate"
		break
	fi
done

log() {
	msg="[renku-ci-e2e] $(date '+%H:%M:%S') $*"
	if [ -n "$SERIAL_DEV" ]; then
		printf '%s\n' "$msg" > "$SERIAL_DEV" 2>/dev/null || true
	fi
	if [ -n "${E2E_LOG:-}" ]; then
		printf '%s\n' "$msg" >> "$E2E_LOG" 2>/dev/null || true
	fi
}

# Wait briefly for secondary RENKU_E2E volume (FAT32 virtio-blk disk) to mount.
E2E_ROOT=""
attempt=0
while [ "$attempt" -lt 20 ]; do
	if [ -f /RENKU_E2E/run-e2e.sh ]; then
		E2E_ROOT="/RENKU_E2E"
		break
	fi
	mountvolume -all >/dev/null 2>&1 || true
	if [ -f /RENKU_E2E/run-e2e.sh ]; then
		E2E_ROOT="/RENKU_E2E"
		break
	fi
	# Fallback: explicitly mount second virtio/ide/scsi disk if unlabeled/unmounted
	for dev in /dev/disk/virtual/virtio_block/1/raw /dev/disk/virtual/virtio_block/*/raw /dev/disk/ata/*/slave/raw /dev/disk/scsi/*/*/raw; do
		if [ -e "$dev" ] && [ ! -f /RENKU_E2E/run-e2e.sh ]; then
			mkdir -p /RENKU_E2E
			mount -t dos "$dev" /RENKU_E2E >/dev/null 2>&1 || true
			if [ -f /RENKU_E2E/run-e2e.sh ]; then
				E2E_ROOT="/RENKU_E2E"
				break
			fi
		fi
	done
	[ -n "$E2E_ROOT" ] && break
	sleep 1
	attempt=$((attempt + 1))
done

# Not a CI E2E boot — exit silently so normal desktop boots are untouched.
if [ -z "$E2E_ROOT" ]; then
	exit 0
fi

export HOME=/boot/home
export PATH="/boot/system/non-packaged/bin:/boot/system/bin:/bin"
export RENKU_RENDERER=software
export RENKU_E2E=1
export RENKU_E2E_DIR="$E2E_ROOT"
export RENKU_E2E_OUT="$E2E_ROOT/out"
export RENKU_HOST_IP="10.0.2.2"

mkdir -p "$RENKU_E2E_OUT"
E2E_LOG="$RENKU_E2E_OUT/e2e.log"
: > "$E2E_LOG"

log "=== RENKU_E2E_START ==="
log "Kernel: $(uname -a)"

# Wait for core desktop services (app_server, Deskbar, package_daemon, net_server).
wait_for_proc() {
	proc="$1"
	limit="$2"
	i=0
	while [ "$i" -lt "$limit" ]; do
		if ps | grep -q "$proc"; then
			return 0
		fi
		sleep 1
		i=$((i + 1))
	done
	return 1
}

wait_for_proc "app_server" 30 || log "WARN: app_server not detected within 30s"
wait_for_proc "Deskbar" 30 || log "WARN: Deskbar not detected within 30s"
wait_for_proc "package_daemon" 20 || log "WARN: package_daemon not detected within 20s"
wait_for_proc "net_server" 20 || log "WARN: net_server not detected within 20s"

# Wait up to 20s for DHCP IPv4 (QEMU SLIRP 10.0.2.15) so network mocks are reachable.
net_i=0
while [ "$net_i" -lt 20 ]; do
	if ifconfig 2>/dev/null | grep -q 'inet addr: 10\.0\.2\.'; then
		log "Network up: $(ifconfig 2>/dev/null | grep 'inet addr:' | tr '\n' ' ')"
		break
	fi
	sleep 1
	net_i=$((net_i + 1))
done

# Wait for initial first-boot ssh-keygen dialog (if any) to complete so screenshots stay clean.
ssh_i=0
while [ "$ssh_i" -lt 15 ]; do
	if ! ps | grep -q 'ssh-keygen'; then
		break
	fi
	sleep 1
	ssh_i=$((ssh_i + 1))
done

# Provide shared helper functions to guest E2E scripts (screenshot on BFS -> FAT32 copy, process cleanup).
cat > /tmp/renku-e2e-helpers.sh << 'HELPERS'
e2e_screenshot() {
	local name="$1"
	local tmp="/tmp/e2e_shot_${name}.png"
	rm -f "$tmp"
	screenshot -s "$tmp" >/dev/null 2>&1 || true
	if [ ! -s "$tmp" ]; then
		echo "ERROR: screenshot failed for $name" >&2
		return 1
	fi
	cp "$tmp" "$RENKU_E2E_OUT/${name}.png"
	rm -f "$tmp"
}

e2e_kill_app() {
	local pattern="$1"
	local pids
	pids="$(ps | grep -F "$pattern" | grep -v grep | awk '{print $(NF-3)}' || true)"
	for p in $pids; do
		kill -9 "$p" 2>/dev/null || true
	done
}

e2e_wait_proc() {
	local pattern="$1"
	local limit="${2:-15}"
	local i=0
	while [ "$i" -lt "$limit" ]; do
		if ps | grep -F "$pattern" | grep -vq grep; then
			return 0
		fi
		sleep 0.5
		i=$((i + 1))
	done
	return 1
}
HELPERS
export RENKU_E2E_HELPERS="/tmp/renku-e2e-helpers.sh"

# Disable remote package repos during CI E2E so pkgman installs local .hpkgs offline & fast.
rm -rf /boot/system/settings/package-repositories/* 2>/dev/null || true

# Install any .hpkg packages staged under /RENKU_E2E/packages/
PKG_FAILED=0
if [ -d "$E2E_ROOT/packages" ]; then
	for pkg in "$E2E_ROOT"/packages/*.hpkg; do
		[ -f "$pkg" ] || continue
		log "Installing package: $pkg"
		if pkgman install -y "$pkg" >> "$E2E_LOG" 2>&1; then
			log "Installed OK: $(basename "$pkg")"
		else
			rc=$?
			log "ERROR: pkgman install failed (rc=$rc) for $pkg"
			PKG_FAILED=1
		fi
	done
	# Give package_daemon a moment to finalize activation links.
	sleep 1
fi

if [ "$PKG_FAILED" -ne 0 ]; then
	printf 'FAIL:pkgman\n' > "$RENKU_E2E_OUT/result.txt"
	log "=== RENKU_E2E_RESULT: FAIL (rc=pkgman) ==="
	sync
	sleep 1
	unmount "$E2E_ROOT" >/dev/null 2>&1 || true
	sync
	shutdown -q
	exit 1
fi

# Run the app's E2E script with full output captured to log + COM2 serial.
log "Running $E2E_ROOT/run-e2e.sh..."
TMP_OUT="/tmp/renku_e2e_run.log"
bash "$E2E_ROOT/run-e2e.sh" > "$TMP_OUT" 2>&1
RC=$?
cat "$TMP_OUT" >> "$E2E_LOG"
if [ -n "$SERIAL_DEV" ]; then
	cat "$TMP_OUT" > "$SERIAL_DEV" 2>/dev/null || true
fi
rm -f "$TMP_OUT"

if [ "$RC" -eq 0 ]; then
	printf 'PASS\n' > "$RENKU_E2E_OUT/result.txt"
	log "=== RENKU_E2E_RESULT: PASS ==="
else
	printf 'FAIL:%d\n' "$RC" > "$RENKU_E2E_OUT/result.txt"
	log "=== RENKU_E2E_RESULT: FAIL (rc=$RC) ==="
fi

sync
sleep 1
unmount "$E2E_ROOT" >/dev/null 2>&1 || true
sync
shutdown -q
