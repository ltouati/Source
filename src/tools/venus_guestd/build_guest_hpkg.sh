#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 RenkuOS Contributors
# All rights reserved.
#
# Build an external, modular RenkuOS Reverse Venus Linux guest firmware
# package (.hpkg) that installs /boot/system/data/venus/{bzImage,initramfs.cpio.gz}
# without embedding GPLv2 binaries into any RenkuOS kernel module.

set -eu

VENDOR="intel"
VERSION="1.0.0-1"
ARCH="x86_64"
KERNEL=""
INITRD=""
OUT_DIR="."
PACKAGE_BIN=""
KERNEL_DESC="Linux 7.0 guest kernel"
DRIVER_DESC="Mesa Vulkan/DRM/KMS drivers"

usage() {
	cat <<EOF
Usage: $0 --kernel <bzImage> --initrd <initramfs.cpio.gz> [options]

Options:
  --vendor <name>        GPU vendor profile (intel|amd|nvidia, default: intel)
  --version <ver>        Package version (default: 1.0.0-1)
  --arch <arch>          Package architecture (default: x86_64)
  --outdir <dir>         Output directory (default: .)
  --package-bin <path>   Path to Haiku 'package' tool (default: auto-detect)
  --kernel-desc <text>   Kernel version provenance note
  --driver-desc <text>   Driver stack provenance note
EOF
	exit 1
}

while [ $# -gt 0 ]; do
	case "$1" in
		--vendor)      [ $# -ge 2 ] || usage; VENDOR="$2"; shift 2 ;;
		--version)     [ $# -ge 2 ] || usage; VERSION="$2"; shift 2 ;;
		--arch)        [ $# -ge 2 ] || usage; ARCH="$2"; shift 2 ;;
		--kernel)      [ $# -ge 2 ] || usage; KERNEL="$2"; shift 2 ;;
		--initrd)      [ $# -ge 2 ] || usage; INITRD="$2"; shift 2 ;;
		--outdir)      [ $# -ge 2 ] || usage; OUT_DIR="$2"; shift 2 ;;
		--package-bin) [ $# -ge 2 ] || usage; PACKAGE_BIN="$2"; shift 2 ;;
		--kernel-desc) [ $# -ge 2 ] || usage; KERNEL_DESC="$2"; shift 2 ;;
		--driver-desc) [ $# -ge 2 ] || usage; DRIVER_DESC="$2"; shift 2 ;;
		-h|--help)     usage ;;
		*)             echo "Unknown option: $1" >&2; usage ;;
	esac
done

case "$VENDOR" in
	*[!a-z0-9_-]*|"") echo "Error: invalid --vendor '$VENDOR'" >&2; exit 1 ;;
esac
case "$VERSION" in
	*[!A-Za-z0-9._~-]*|"") echo "Error: invalid --version '$VERSION'" >&2; exit 1 ;;
esac
case "$ARCH" in
	*[!a-z0-9_]*|"") echo "Error: invalid --arch '$ARCH'" >&2; exit 1 ;;
esac

[ -f "$KERNEL" ] || { echo "Error: --kernel '$KERNEL' not found" >&2; usage; }
[ -f "$INITRD" ] || { echo "Error: --initrd '$INITRD' not found" >&2; usage; }

if [ -z "$PACKAGE_BIN" ]; then
	if command -v package >/dev/null 2>&1; then
		PACKAGE_BIN="$(command -v package)"
	else
		echo "Error: Haiku 'package' tool not found; pass --package-bin <path>" >&2
		exit 1
	fi
fi

PKG_NAME="renku_venus_guest_${VENDOR}"
PKG_FILE="${OUT_DIR}/${PKG_NAME}-${VERSION}-${ARCH}.hpkg"
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/data/venus" "$OUT_DIR"
cp "$KERNEL" "$STAGE/data/venus/bzImage"
cp "$INITRD" "$STAGE/data/venus/initramfs.cpio.gz"
printf '%s\n' "$VENDOR" > "$STAGE/data/venus/profile"
chmod 0644 "$STAGE/data/venus/bzImage" "$STAGE/data/venus/initramfs.cpio.gz" \
	"$STAGE/data/venus/profile"

K_SHA="$(sha256sum "$KERNEL" | awk '{print $1}')"
I_SHA="$(sha256sum "$INITRD" | awk '{print $1}')"

cat > "$STAGE/data/venus/PROVENANCE.txt" <<EOF
Package: ${PKG_NAME}-${VERSION}-${ARCH}
Vendor Profile: ${VENDOR}
Kernel: ${KERNEL_DESC} (sha256=${K_SHA})
Drivers: ${DRIVER_DESC} (sha256=${I_SHA})

Licensing Notice:
This external firmware package contains a Linux guest kernel (GNU GPL v2),
initramfs userland utilities (GNU GPL v2 / MIT), Mesa Vulkan/DRM drivers (MIT),
and RenkuOS venus_guestd / renku_venus.ko guest components (MIT / GPL v2).
It is shipped independently from the MIT-licensed RenkuOS kernel and NVMM
hypervisor and loaded exclusively into an isolated NVMM guest VM.
EOF
chmod 0644 "$STAGE/data/venus/PROVENANCE.txt"

cat > "$STAGE/.PackageInfo" <<EOF
name			${PKG_NAME}
version			${VERSION}
architecture	${ARCH}
summary			"RenkuOS Reverse Venus Linux GPU microVM guest image (${VENDOR})"
description		"External Linux GPU microVM guest kernel and initramfs firmware image for RenkuOS Reverse Venus (${VENDOR} profile). Installs to /boot/system/data/venus/ without embedding GPLv2 binaries into the RenkuOS kernel."
packager		"RenkuOS Build System"
vendor			"RenkuOS Project"

copyrights {
	"Linux Kernel Contributors"
	"Mesa 3D Graphics Library Contributors"
	"2026 RenkuOS Contributors"
}
licenses {
	"GNU GPL v2"
	"MIT"
}

provides {
	${PKG_NAME} = ${VERSION}
	renku_venus_guest = ${VERSION}
}

conflicts {
	renku_venus_guest
}

requires {
	haiku >= R1~beta1
}
EOF

"$PACKAGE_BIN" create -C "$STAGE" "$PKG_FILE"
echo "Built: $PKG_FILE ($(du -h "$PKG_FILE" | awk '{print $1}'))"
"$PACKAGE_BIN" list "$PKG_FILE"
