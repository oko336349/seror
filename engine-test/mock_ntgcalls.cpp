#include "mock_ntgcalls.hpp"
#include <cstdlib>
#include <cstring>
#include <chrono>

MockState& mock() { static MockState s; return s; }
static ntg_instance* const kInst = reinterpret_cast<ntg_instance*>(0x1000);
static std::string gLastErr;

extern "C" {
void ntg_set_log_callback(ntg_log_cb, void*) {}
const char* ntg_get_version(void) { return "mock-1.0"; }
const char* ntg_last_error(void) { return gLastErr.c_str(); }
ntg_instance* ntg_instance_create(void) { return kInst; }
void ntg_instance_destroy(ntg_instance*) { auto& s = mock(); std::thread t; { std::lock_guard<std::mutex> lk(s.m); t = std::move(s.th); } if (t.joinable()) t.join(); }
void ntg_string_free(char* v) { free(v); }
ntg_result ntg_create_call(ntg_instance*, int64_t, char** out) {
    auto& s = mock(); std::lock_guard<std::mutex> lk(s.m); s.createCalls++;
    if (s.failCreate != NTG_OK) { gLastErr = "mock create failed"; return s.failCreate; }
    *out = strdup(s.payload.c_str()); return NTG_OK;
}
ntg_result ntg_set_stream_sources(ntg_instance*, int64_t, ntg_stream_mode mode, ntg_media_description md) {
    auto& s = mock(); std::lock_guard<std::mutex> lk(s.m);
    if (mode == NTG_STREAM_MODE_CAPTURE && md.microphone) {
        s.srcCaptureCalls++; s.capSource = md.microphone->media_source; s.capRate = md.microphone->sample_rate;
        s.capCh = md.microphone->channel_count; s.capInput = md.microphone->input ? md.microphone->input : "";
    } else if (mode == NTG_STREAM_MODE_PLAYBACK) s.srcPlaybackCalls++;
    return NTG_OK;
}
ntg_result ntg_connect(ntg_instance*, int64_t, const char* params, bool) {
    auto& s = mock(); std::lock_guard<std::mutex> lk(s.m); s.connectCalls++; s.connectParams = params ? params : "";
    if (s.failConnect != NTG_OK) { gLastErr = "mock: rtmp unsupported here"; return s.failConnect; }
    if (s.autoConnect && s.connCb) {
        if (s.th.joinable()) s.th.join();
        auto cb = s.connCb; void* u = s.connUser; int d = s.connectDelayMs;
        s.th = std::thread([cb, u, d] {
            std::this_thread::sleep_for(std::chrono::milliseconds(d));
            ntg_connection_info ci; ci.state = NTG_CONNECTION_STATE_CONNECTED; ci.kind = NTG_CONNECTION_KIND_NORMAL;
            cb(kInst, 1, ci, u);
        });
    }
    return NTG_OK;
}
ntg_result ntg_send_external_frame(ntg_instance*, int64_t, ntg_stream_device dev, const uint8_t* data, size_t len, ntg_frame_data) {
    auto& s = mock(); std::lock_guard<std::mutex> lk(s.m);
    if (dev != NTG_STREAM_DEVICE_MICROPHONE) s.wrongDevice = true;
    s.frames++; s.bytes += len; s.lastFrameLen = len;
    if (s.samples.size() < 480000) { const int16_t* p = (const int16_t*)data; s.samples.insert(s.samples.end(), p, p + len / 2); }
    return NTG_OK;
}
ntg_result ntg_stop(ntg_instance*, int64_t) { auto& s = mock(); std::lock_guard<std::mutex> lk(s.m); s.stopCalls++; return NTG_OK; }
ntg_result ntg_mute(ntg_instance*, int64_t, bool* o) { auto& s = mock(); std::lock_guard<std::mutex> lk(s.m); s.muteCalls++; *o = true; return NTG_OK; }
ntg_result ntg_unmute(ntg_instance*, int64_t, bool* o) { auto& s = mock(); std::lock_guard<std::mutex> lk(s.m); s.unmuteCalls++; *o = true; return NTG_OK; }
ntg_result ntg_pause(ntg_instance*, int64_t, bool* o) { *o = true; return NTG_OK; }
ntg_result ntg_resume(ntg_instance*, int64_t, bool* o) { *o = true; return NTG_OK; }
ntg_result ntg_cpu_usage(ntg_instance*, double* o) { *o = 3.5; return NTG_OK; }
ntg_result ntg_ping(char** o) { *o = strdup("pong"); return NTG_OK; }
ntg_result ntg_get_media_devices(ntg_media_devices* o) { std::memset(o, 0, sizeof *o); o->microphone_len = 1; return NTG_OK; }
void ntg_media_devices_free(ntg_media_devices*) {}
ntg_result ntg_get_protocol(ntg_protocol* o) { std::memset(o, 0, sizeof *o); o->min_layer = 92; o->max_layer = 92; o->udp_p2p = true; o->udp_reflector = true; return NTG_OK; }
void ntg_protocol_free(ntg_protocol*) {}
ntg_result ntg_get_state(ntg_instance*, int64_t, ntg_media_state* o) { std::memset(o, 0, sizeof *o); return NTG_OK; }
void ntg_media_state_free(ntg_media_state*) {}
ntg_result ntg_get_call_type(ntg_instance*, int64_t, ntg_call_type* o) { *o = NTG_CALL_TYPE_GROUP; return NTG_OK; }
ntg_result ntg_get_connection_mode(ntg_instance*, int64_t, ntg_connection_mode* o) { *o = NTG_CONNECTION_MODE_RTC; return NTG_OK; }
ntg_result ntg_time(ntg_instance*, int64_t, ntg_stream_mode, uint64_t* o) { *o = 7; return NTG_OK; }
ntg_result ntg_on_connection_change_callback(ntg_instance*, ntg_connection_change_callback_cb cb, void* u) { auto& s = mock(); std::lock_guard<std::mutex> lk(s.m); s.connCb = cb; s.connUser = u; return NTG_OK; }
ntg_result ntg_on_stream_end_callback(ntg_instance*, ntg_stream_end_callback_cb, void*) { return NTG_OK; }
ntg_result ntg_on_remote_source_change_callback(ntg_instance*, ntg_remote_source_change_callback_cb, void*) { return NTG_OK; }
ntg_result ntg_on_frames_callback(ntg_instance*, ntg_frames_callback_cb cb, void* u) { auto& s = mock(); std::lock_guard<std::mutex> lk(s.m); s.framesCb = cb; s.framesUser = u; return NTG_OK; }
}
