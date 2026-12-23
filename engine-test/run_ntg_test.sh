#!/bin/sh
# يبني ويشغّل اختبار محرك NTgCalls على لينكس/ماك (مع مكتبة محاكاة) — لا يحتاج Theos ولا iOS SDK.
set -e
cd "$(dirname "$0")"
g++ -std=c++17 -O1 -g -Wall -Wextra -DDS_HAS_NTGCALLS=1 -I../libs/include ntg_test.cpp mock_ntgcalls.cpp -o ntg_test -pthread
./ntg_test
