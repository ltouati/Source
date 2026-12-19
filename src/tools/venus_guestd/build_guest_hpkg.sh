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
VERSION="1.0.0-2"
ARCH="x86_64"
LAYOUT="modular"
META_MODE=0
META_VENDORS="intel,amd,nvidia"
KERNEL=""
INITRD=""
OUT_DIR="."
PACKAGE_BIN=""
KERNEL_DESC="Linux 7.0 guest kernel"
DRIVER_DESC="Mesa Vulkan/DRM/KMS drivers"

usage() {
	cat <<EOF
Usage:
  $0 --kernel <bzImage> --initrd <initramfs.cpio.gz> [options]
  $0 --meta [--vendors intel,amd,nvidia] --version <ver> [options]

Options:
  --vendor <name>        GPU vendor profile (intel|amd|nvidia, default: intel)
  --layout <mode>        Install layout: modular (/data/venus/<vendor>, default)
                         or legacy (/data/venus, conflicts across vendors)
  --meta                 Build renku_venus_guest meta-package requiring vendors
  --vendors <csv>        Comma-separated vendor list for --meta (default: intel,amd,nvidia)
  --version <ver>        Package version (default: 1.0.0-2)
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
		--layout)      [ $# -ge 2 ] || usage; LAYOUT="$2"; shift 2 ;;
		--meta)        META_MODE=1; shift 1 ;;
		--vendors)     [ $# -ge 2 ] || usage; META_VENDORS="$2"; shift 2 ;;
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
case "$LAYOUT" in
	modular|legacy) ;;
	*) echo "Error: invalid --layout '$LAYOUT' (expected modular|legacy)" >&2; exit 1 ;;
esac
case "$VERSION" in
	*[!A-Za-z0-9._~-]*|"") echo "Error: invalid --version '$VERSION'" >&2; exit 1 ;;
esac
case "$ARCH" in
	*[!a-z0-9_]*|"") echo "Error: invalid --arch '$ARCH'" >&2; exit 1 ;;
esac

if [ -z "$PACKAGE_BIN" ]; then
	if command -v package >/dev/null 2>&1; then
		PACKAGE_BIN="$(command -v package)"
	else
		echo "Error: Haiku 'package' tool not found; pass --package-bin <path>" >&2
		exit 1
	fi
fi

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT INT TERM HUP
mkdir -p "$OUT_DIR"

if [ "$META_MODE" -eq 1 ]; then
	PKG_NAME="renku_venus_guest"
	PKG_FILE="${OUT_DIR}/${PKG_NAME}-${VERSION}-${ARCH}.hpkg"
	case "$META_VENDORS" in
		*[!a-z0-9_,-]*|"") echo "Error: invalid --vendors '$META_VENDORS'" >&2; exit 1 ;;
	esac
	REQUIRES_BLOCK=""
	OLD_IFS="$IFS"
	IFS=','
	set -f
	for v in $META_VENDORS; do
		case "$v" in
			*[!a-z0-9_-]*|"") set +f; IFS="$OLD_IFS"; echo "Error: invalid vendor '$v' in --vendors" >&2; exit 1 ;;
		esac
		REQUIRES_BLOCK="${REQUIRES_BLOCK}	renku_venus_guest_${v} >= ${VERSION}
"
	done
	set +f
	IFS="$OLD_IFS"
	[ -n "$REQUIRES_BLOCK" ] || { echo "Error: --vendors must not be empty" >&2; exit 1; }

	cat > "$STAGE/.PackageInfo" <<EOF
name			${PKG_NAME}
version			${VERSION}
architecture	${ARCH}
summary			"RenkuOS Reverse Venus Linux GPU microVM guest bundle"
description		"Meta-package pulling in modular RenkuOS Reverse Venus Linux GPU microVM guest images (${META_VENDORS}) installed under /boot/system/data/venus/<vendor>/."
packager		"RenkuOS Build System"
vendor			"RenkuOS Project"

copyrights {
	"2026 RenkuOS Contributors"
}
licenses {
	"MIT"
}

provides {
	${PKG_NAME} = ${VERSION}
}

requires {
	haiku >= R1~beta1
${REQUIRES_BLOCK}}
EOF
	"$PACKAGE_BIN" create -C "$STAGE" "$PKG_FILE"
	echo "Built: $PKG_FILE ($(du -h "$PKG_FILE" | awk '{print $1}'))"
	"$PACKAGE_BIN" list "$PKG_FILE"
	exit 0
fi

[ -f "$KERNEL" ] || { echo "Error: --kernel '$KERNEL' not found" >&2; usage; }
[ -f "$INITRD" ] || { echo "Error: --initrd '$INITRD' not found" >&2; usage; }

PKG_NAME="renku_venus_guest_${VENDOR}"
PKG_FILE="${OUT_DIR}/${PKG_NAME}-${VERSION}-${ARCH}.hpkg"

if [ "$LAYOUT" = "modular" ]; then
	REL_DIR="data/venus/${VENDOR}"
	PROVIDES_EXTRA=""
	CONFLICTS_BLOCK=""
else
	REL_DIR="data/venus"
	PROVIDES_EXTRA="	renku_venus_guest = ${VERSION}
"
	CONFLICTS_BLOCK="conflicts {
	renku_venus_guest
}
"
fi

mkdir -p "$STAGE/$REL_DIR"
cp "$KERNEL" "$STAGE/$REL_DIR/bzImage"
cp "$INITRD" "$STAGE/$REL_DIR/initramfs.cpio.gz"
printf '%s\n' "$VENDOR" > "$STAGE/$REL_DIR/profile"
chmod 0644 "$STAGE/$REL_DIR/bzImage" "$STAGE/$REL_DIR/initramfs.cpio.gz" \
	"$STAGE/$REL_DIR/profile"

K_SHA="$(sha256sum "$STAGE/$REL_DIR/bzImage" | awk '{print $1}')"
I_SHA="$(sha256sum "$STAGE/$REL_DIR/initramfs.cpio.gz" | awk '{print $1}')"

cat > "$STAGE/$REL_DIR/PROVENANCE.txt" <<EOF
Package: ${PKG_NAME}-${VERSION}-${ARCH}
Vendor Profile: ${VENDOR}
Layout: ${LAYOUT} (/boot/system/${REL_DIR})
Kernel: ${KERNEL_DESC} (sha256=${K_SHA})
Drivers: ${DRIVER_DESC} (sha256=${I_SHA})

Licensing Notice:
This external firmware package contains a Linux guest kernel (GNU GPL v2),
initramfs userland utilities (GNU GPL v2 / MIT), Mesa Vulkan/DRM drivers (MIT),
and RenkuOS venus_guestd / renku_venus.ko guest components (MIT / GPL v2).
It is shipped independently from the MIT-licensed RenkuOS kernel and NVMM
hypervisor and loaded exclusively into an isolated NVMM guest VM.
EOF
chmod 0644 "$STAGE/$REL_DIR/PROVENANCE.txt"

cat > "$STAGE/.PackageInfo" <<EOF
name			${PKG_NAME}
version			${VERSION}
architecture	${ARCH}
summary			"RenkuOS Reverse Venus Linux GPU microVM guest image (${VENDOR})"
description		"External Linux GPU microVM guest kernel and initramfs firmware image for RenkuOS Reverse Venus (${VENDOR} profile). Installs to /boot/system/${REL_DIR}/ without embedding GPLv2 binaries into the RenkuOS kernel."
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
${PROVIDES_EXTRA}}

${CONFLICTS_BLOCK}requires {
	haiku >= R1~beta1
}
EOF

"$PACKAGE_BIN" create -C "$STAGE" "$PKG_FILE"
echo "Built: $PKG_FILE ($(du -h "$PKG_FILE" | awk '{print $1}'))"
"$PACKAGE_BIN" list "$PKG_FILE"
