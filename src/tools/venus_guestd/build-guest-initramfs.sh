#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 RenkuOS Contributors
#
# Build a minimal Linux x86_64 initramfs containing venus_guestd (and optional
# Mesa lavapipe + libvirglrenderer shared libraries from the build host) for
# booting inside RenkuOS gpu_microvm.

set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_CPIO="${1:-$SCRIPT_DIR/venus-guest-initramfs.cpio.gz}"
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

make -C "$SCRIPT_DIR" venus_guestd

mkdir -p "$STAGE/bin" "$STAGE/dev" "$STAGE/proc" "$STAGE/sys" \
	"$STAGE/lib" "$STAGE/lib64" "$STAGE/usr/lib" "$STAGE/etc/vulkan/icd.d"

cp "$SCRIPT_DIR/venus_guestd" "$STAGE/bin/venus_guestd"
chmod +x "$STAGE/bin/venus_guestd"

copy_with_deps() {
	bin="$1"
	[ -e "$bin" ] || return 0
	ldd "$bin" 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i ~ /^\//) print $i}' | while read -r lib; do
		[ -e "$lib" ] || continue
		dest="$STAGE$lib"
		mkdir -p "$(dirname "$dest")"
		cp -L "$lib" "$dest" 2>/dev/null || true
	done
}

copy_with_deps "$SCRIPT_DIR/venus_guestd"

for candidate in \
	/usr/libexec/virgl_render_server \
	/usr/lib/x86_64-linux-gnu/libvulkan.so.1 \
	/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so \
	/usr/lib/x86_64-linux-gnu/libvirglrenderer.so.1 \
	/usr/lib64/libvulkan.so.1 \
	/usr/lib64/libvulkan_lvp.so \
	/usr/lib64/libvirglrenderer.so.1; do
	if [ -e "$candidate" ]; then
		dest="$STAGE$candidate"
		mkdir -p "$(dirname "$dest")"
		cp -L "$candidate" "$dest"
		copy_with_deps "$candidate"
	fi
done

for icd in /usr/share/vulkan/icd.d/lvp_icd*.json; do
	if [ -e "$icd" ]; then
		mkdir -p "$STAGE/usr/share/vulkan/icd.d"
		cp "$icd" "$STAGE/usr/share/vulkan/icd.d/"
	fi
done

if command -v busybox >/dev/null 2>&1; then
	cp "$(command -v busybox)" "$STAGE/bin/busybox"
	copy_with_deps "$STAGE/bin/busybox"
	for applets in sh mount echo ls cat sleep; do
		ln -sf busybox "$STAGE/bin/$applets"
	done
fi

cat > "$STAGE/init" <<'EOF'
#!/bin/sh
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true
echo "renku-venus-guest: starting venus_guestd..."
exec /bin/venus_guestd --verbose
EOF
chmod +x "$STAGE/init"

(cd "$STAGE" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9) > "$OUT_CPIO"
echo "Built $OUT_CPIO"
