#!/bin/bash
# يبني حزمة .deb لجيلبريك rootless (Dopamine) من الـ dylib الجاهز + فلتر الحقن + صفحة الإعدادات.
# الاستخدام: tools/make-jb-deb.sh <مسار AflatoonSuite.dylib> [مجلد الإخراج]
set -euo pipefail
DYLIB="${1:?usage: make-jb-deb.sh <AflatoonSuite.dylib> [outdir]}"
OUT="${2:-out}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VER="$(sed -n 's/^Version: *//p' "$ROOT/control" | head -1)"
[ -n "$VER" ] || { echo "no Version in control"; exit 1; }

PKG="$ROOT/.jbpkg"
LIB="$PKG/var/jb/Library/MobileSubstrate/DynamicLibraries"
PREF="$PKG/var/jb/Library/PreferenceLoader/Preferences"
rm -rf "$PKG"
mkdir -p "$PKG/DEBIAN" "$LIB" "$PREF"

cp "$DYLIB" "$LIB/AflatoonSuite.dylib"
cp "$ROOT/jb/AflatoonSuite.plist" "$LIB/AflatoonSuite.plist"
cp "$ROOT/jb/Preferences/AflatoonSuite.plist" "$PREF/AflatoonSuite.plist"
ldid -S "$LIB/AflatoonSuite.dylib" || echo "warning: ldid failed (dylib may already be signed)"
sed "s/@VERSION@/$VER/" "$ROOT/jb/control.template" > "$PKG/DEBIAN/control"

mkdir -p "$OUT"
DEB="$OUT/com.aflatoon.suite_${VER}_iphoneos-arm64.deb"
dpkg-deb --root-owner-group -Zgzip -b "$PKG" "$DEB"
echo "built: $DEB"
dpkg-deb -c "$DEB"
