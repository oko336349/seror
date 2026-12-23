// محاكاة لواجهة ntgcalls C (للاختبار على لينكس فقط): تسجّل الاستدعاءات وتُظهر سلوكاً قابلاً للتحكم.
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "ntgcalls.h"

struct MockState {
    std::mutex m;
    // إعدادات التحكم
    ntg_result failConnect = NTG_OK;
    ntg_result failCreate = NTG_OK;
    bool autoConnect = true;
    int connectDelayMs = 40;
    std::string payload = "{\"ssrc\":4242,\"ufrag\":\"abc\",\"pwd\":\"x\"}";
    // ما سُجّل
    std::string connectParams; int connectCalls = 0, createCalls = 0, stopCalls = 0, muteCalls = 0, unmuteCalls = 0;
    int srcCaptureCalls = 0, srcPlaybackCalls = 0;
    ntg_media_source capSource = NTG_MEDIA_SOURCE_UNKNOWN; uint32_t capRate = 0; int capCh = 0; std::string capInput;
    uint64_t frames = 0, bytes = 0; size_t lastFrameLen = 0; bool wrongDevice = false;
    std::vector<int16_t> samples;                 // أول 10 ثوانٍ
    ntg_connection_change_callback_cb connCb = nullptr; void* connUser = nullptr;
    ntg_frames_callback_cb framesCb = nullptr; void* framesUser = nullptr;
    std::thread th;
    void reset() {
        std::lock_guard<std::mutex> lk(m);
        if (th.joinable()) th.join();
        failConnect = NTG_OK; failCreate = NTG_OK; autoConnect = true; connectDelayMs = 40;
        payload = "{\"ssrc\":4242,\"ufrag\":\"abc\",\"pwd\":\"x\"}";
        connectParams.clear(); connectCalls = createCalls = stopCalls = muteCalls = unmuteCalls = 0;
        srcCaptureCalls = srcPlaybackCalls = 0; capSource = NTG_MEDIA_SOURCE_UNKNOWN; capRate = 0; capCh = 0; capInput.clear();
        frames = bytes = 0; lastFrameLen = 0; wrongDevice = false; samples.clear(); connCb = nullptr; framesCb = nullptr;
    }
};
MockState& mock();
