#!/usr/bin/env bash
set -euo pipefail

# Fetches the pinned MoltenVK release and stages its dynamic iOS framework at
# 3rdparty/MoltenVK/MoltenVK.framework, where the app target in CMakeLists.txt
# picks it up for embedding (VKLoader dlopens it at run time; nothing links
# against it). Idempotent: a matching version stamp makes this a no-op.
#
# The download is checksum-verified the same way build-ios-ipa.sh verifies
# rustup-init. To move to a newer MoltenVK, bump both values below with the
# sha256 of the new MoltenVK-ios.tar.

MOLTENVK_VERSION="v1.4.2"
MOLTENVK_TAR_SHA256="b5d947b1660e6e9fed40b9cd2387e160aaab9e80b775c0cef7e14059405178c1"
MOLTENVK_URL="https://github.com/KhronosGroup/MoltenVK/releases/download/${MOLTENVK_VERSION}/MoltenVK-ios.tar"

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST_DIR="$ROOT_DIR/3rdparty/MoltenVK"
FRAMEWORK="$DEST_DIR/MoltenVK.framework"
STAMP="$DEST_DIR/VERSION"

if [ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$MOLTENVK_VERSION" ] && [ -f "$FRAMEWORK/MoltenVK" ]; then
	echo "MoltenVK $MOLTENVK_VERSION already staged at $FRAMEWORK"
	exit 0
fi

for tool in curl tar shasum; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		echo "error: required tool '$tool' was not found." >&2
		exit 1
	fi
done

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

echo "Downloading MoltenVK $MOLTENVK_VERSION (MoltenVK-ios.tar)..."
curl --proto '=https' --tlsv1.2 --fail --location --silent --show-error \
	"$MOLTENVK_URL" --output "$WORK_DIR/MoltenVK-ios.tar"

actual_hash="$(shasum -a 256 "$WORK_DIR/MoltenVK-ios.tar" | awk '{print $1}')"
if [ "$actual_hash" != "$MOLTENVK_TAR_SHA256" ]; then
	echo "error: MoltenVK tar checksum verification failed." >&2
	echo "  expected: $MOLTENVK_TAR_SHA256" >&2
	echo "  actual:   $actual_hash" >&2
	exit 1
fi

tar -xf "$WORK_DIR/MoltenVK-ios.tar" -C "$WORK_DIR"

# The dynamic xcframework's only slice in the iOS tarball is the device one.
SLICE="$WORK_DIR/MoltenVK/MoltenVK/dynamic/MoltenVK.xcframework/ios-arm64/MoltenVK.framework"
if [ ! -f "$SLICE/MoltenVK" ]; then
	echo "error: $SLICE/MoltenVK not found in the MoltenVK tarball; its layout changed." >&2
	exit 1
fi

mkdir -p "$DEST_DIR"
rm -rf "$FRAMEWORK"
cp -R "$SLICE" "$FRAMEWORK"
printf '%s\n' "$MOLTENVK_VERSION" > "$STAMP"
echo "Staged MoltenVK $MOLTENVK_VERSION at $FRAMEWORK"
