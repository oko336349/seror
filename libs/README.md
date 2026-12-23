# libs/ — مكتبات خارجية اختيارية

ضع هنا مخرجات `build-ntgcalls-ios.yml` (Artifact باسم `ntgcalls-ios`):

- `libs/libntgcalls.a` — المكتبة (لـ iOS arm64 فقط)
- `libs/include/ntgcalls.h` — الهيدر

عند وجود `libntgcalls.a` يربطها الـ Makefile تلقائياً ويعرّف `DS_HAS_NTGCALLS=1`، فيتحول زر «NTgCalls» بالمنيو إلى «مرتبطة بالأداة».
إن لم تضعها، يُبنى المشروع بدونها بدون أي مشكلة.

> v4.20.0: `include/ntgcalls.h` موجود الآن (واجهة C مولَّدة، واحدة لكل المنصات). يبقى فقط `libntgcalls.a` الخاص بـ **iOS arm64**.
> ملف `ntgcalls_macos-arm64-static_libs` لا يصلح للربط على iOS. تحقق: `lipo -info libs/libntgcalls.a` و`vtool -show-build libs/libntgcalls.a` (المنصة iOS).
