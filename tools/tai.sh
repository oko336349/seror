#!/bin/bash
# tai.sh — مثبّت Theos + SDK على الآيفون (بفكرة Theos Auto Installer من Randy420، مكتوب من الصفر لمشروع AflatoonSuite)
# يعمل على الجلبريك rootless (/var/jb) و rootful.
#
#   ./tools/tai.sh install        تثبيت Theos (بالمثبّت الرسمي من theos) + آخر SDK
#   ./tools/tai.sh update         تحديث Theos
#   ./tools/tai.sh list           عرض الـ SDK المتاحة للتنزيل والمثبّتة
#   ./tools/tai.sh sdk 16.5       تنزيل SDK محدد (iPhoneOS16.5.sdk)
#   ./tools/tai.sh clean 16.5     حذف كل الـ SDK ما عدا المحدد (لتوفير المساحة)
#   ./tools/tai.sh build [16.5]   بناء المشروع (FINALPACKAGE) بالـ SDK المحدد أو أحدث المثبّت
set -e

THEOS="${THEOS:-$HOME/theos}"
SDKS_REPO="theos/sdks"
PROJ="$(cd "$(dirname "$0")/.." && pwd)"

say()  { printf '\033[1;32m==>\033[0m %s\n' "$*"; }
die()  { printf '\033[1;31m✗\033[0m %s\n' "$*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "الأمر $1 غير موجود. ثبّته أولاً (مثلاً: apt install $1)"; }

installed_sdks() { ls -1d "$THEOS"/sdks/iPhoneOS*.sdk 2>/dev/null | sed 's,.*/iPhoneOS,,; s,\.sdk$,,' | sort -V; }

remote_sdks() {
    need curl
    curl -fsSL "https://api.github.com/repos/$SDKS_REPO/contents" \
      | grep -o '"name": *"iPhoneOS[0-9.]*\.sdk"' | sed 's/.*iPhoneOS//; s/\.sdk"//' | sort -V
}

get_sdk() {
    local v="$1"; [ -n "$v" ] || die "حدد الإصدار، مثلاً: tai.sh sdk 16.5"
    need curl; need tar
    mkdir -p "$THEOS/sdks"
    if [ -d "$THEOS/sdks/iPhoneOS$v.sdk" ]; then say "iPhoneOS$v.sdk مثبّت مسبقاً"; return; fi
    say "تنزيل iPhoneOS$v.sdk (يُنزَّل أرشيف المستودع ويُستخرج المجلد المطلوب فقط)..."
    curl -fL "https://github.com/$SDKS_REPO/archive/refs/heads/master.tar.gz" \
      | tar -xz -C "$THEOS/sdks" --strip-components=1 "sdks-master/iPhoneOS$v.sdk" \
      || die "فشل التنزيل أو الإصدار غير موجود. شغّل: tai.sh list"
    [ -d "$THEOS/sdks/iPhoneOS$v.sdk" ] || die "لم يُعثر على iPhoneOS$v.sdk في المستودع"
    say "تم: $THEOS/sdks/iPhoneOS$v.sdk"
}

case "${1:-help}" in
  install)
    need curl
    if [ -d "$THEOS/makefiles" ]; then say "Theos مثبّت مسبقاً في $THEOS"
    else
      say "تثبيت Theos بالمثبّت الرسمي (يثبّت أدوات البناء المطلوبة عبر apt)..."
      bash -c "$(curl -fsSL https://raw.githubusercontent.com/theos/theos/master/bin/install-theos)"
    fi
    [ -n "$(installed_sdks)" ] || get_sdk "$(remote_sdks | tail -1)"
    say "أضف هذا السطر إلى ~/.bashrc أو ~/.zshrc:  export THEOS=$THEOS"
    ;;
  update)
    [ -x "$THEOS/bin/update-theos" ] || die "Theos غير مثبّت. شغّل: tai.sh install"
    "$THEOS/bin/update-theos"
    ;;
  list)
    say "المثبّت:";  installed_sdks | sed 's/^/   iOS /' || true
    say "المتاح للتنزيل:"; remote_sdks | sed 's/^/   iOS /'
    ;;
  sdk)   get_sdk "$2" ;;
  clean)
    [ -n "$2" ] || die "حدد الإصدار الذي تريد إبقاءه، مثلاً: tai.sh clean 16.5"
    [ -d "$THEOS/sdks/iPhoneOS$2.sdk" ] || die "iPhoneOS$2.sdk غير مثبّت، فلن يُحذف شيء"
    for v in $(installed_sdks); do [ "$v" = "$2" ] || { say "حذف iPhoneOS$v.sdk"; rm -rf "$THEOS/sdks/iPhoneOS$v.sdk"; }; done
    ;;
  build)
    [ -d "$THEOS/makefiles" ] || die "Theos غير مثبّت. شغّل: tai.sh install"
    v="${2:-$(installed_sdks | tail -1)}"; [ -n "$v" ] || die "لا يوجد SDK مثبّت. شغّل: tai.sh sdk <الإصدار>"
    say "بناء AflatoonSuite بـ iPhoneOS$v.sdk"
    cd "$PROJ" && THEOS="$THEOS" make clean package FINALPACKAGE=1 SDK_VERSION="$v"
    say "الحزمة في: $PROJ/packages"
    ;;
  *)
    sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
    ;;
esac
