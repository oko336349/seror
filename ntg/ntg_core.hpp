// ============================================================================
//  ntg_core.hpp — محرك NTgCalls لأداة Aflatoon (C++17 خالص، بدون أي ObjC)
//  يجمع من المشروعين اللذين رُفعا:
//   • ntgcalls : مصدر EXTERNAL (إطارات PCM خام)، RTMP، اتصال مجموعات عبر الجسر،
//                حالة الاتصال، CPU، Ping، البروتوكول، الأجهزة، مراقبة الاستقبال
//   • tgcalls  : مصدر Raw بإطارات 10ms، مصادر File/FFmpeg، كتم/إيقاف مؤقت/مستوى الصوت،
//                كشف الكلام (VAD)، ومنطق «الجسر» لانضمام/مغادرة المحادثة الصوتية عبر Pyrogram
//  القيم الافتراضية للتأخير مستلهمة من ثوابت مكتبة Telegram المرفوعة:
//   jitter أدنى 50ms (Balanced) ، ptime 120ms (Stable) ، إطار 10ms (Raw device)
//  عند DS_HAS_NTGCALLS=0 يبقى المحرك كاملاً عدا الجلسة (تُرجع «غير مرتبطة»).
// ============================================================================
#pragma once
#ifndef DS_HAS_NTGCALLS
#define DS_HAS_NTGCALLS 0
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#if DS_HAS_NTGCALLS
#include "ntgcalls.h"
#endif

namespace dsntg {

constexpr int kRate  = 48000;            // معدل العينة المرسَل إلى NTgCalls
constexpr int kFrame = 480;              // 10ms @ 48k (نفس إطار RawAudioDevice في tgcalls)
constexpr int kRingCap = kRate;          // ثانية واحدة كحد أقصى للمخزن

inline int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

inline float softLimit(float x) {        // نفس ليميتر الأداة: tanh فوق 0.85
    float a = std::fabs(x);
    if (a <= 0.85f) return x;
    float y = 0.85f + 0.15f * std::tanh((a - 0.85f) / 0.15f);
    return x < 0 ? -y : y;
}

inline int16_t toS16(float x) {
    float v = x * 32767.0f;
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    return (int16_t)std::lrintf(v);
}

// ---------------------------------------------------------------- دوال الشبكة «الحقيقية»
// الأداة تخطف connect/getaddrinfo (بروكسي + قواعد DNS). سوكت الجسر يجب أن يتجاوزها فيذهب مباشرة للشبكة
// المحلية؛ Tweak.xm يضبط المؤشرين على orig_connect/orig_getaddrinfo قبل أول استخدام.
using ConnectFn = int (*)(int, const struct sockaddr*, socklen_t);
using GaiFn = int (*)(const char*, const char*, const struct addrinfo*, struct addrinfo**);
inline ConnectFn& realConnect() { static ConnectFn f = &::connect; return f; }
inline GaiFn& realGai() { static GaiFn f = &::getaddrinfo; return f; }

// ---------------------------------------------------------------- Base64 (للجسر)
inline std::string b64enc(const std::string& in) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o; o.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < in.size()) {
        uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8) | (uint8_t)in[i + 2];
        o += T[(v >> 18) & 63]; o += T[(v >> 12) & 63]; o += T[(v >> 6) & 63]; o += T[v & 63];
        i += 3;
    }
    if (i + 1 == in.size()) {
        uint32_t v = (uint8_t)in[i] << 16;
        o += T[(v >> 18) & 63]; o += T[(v >> 12) & 63]; o += "==";
    } else if (i + 2 == in.size()) {
        uint32_t v = ((uint8_t)in[i] << 16) | ((uint8_t)in[i + 1] << 8);
        o += T[(v >> 18) & 63]; o += T[(v >> 12) & 63]; o += T[(v >> 6) & 63]; o += '=';
    }
    return o;
}

inline bool b64dec(const std::string& in, std::string& out) {
    out.clear();
    uint32_t acc = 0; int bits = 0;
    for (char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        else if (c == '\r' || c == '\n' || c == ' ') continue;
        else return false;
        acc = (acc << 6) | (uint32_t)v; bits += 6;
        if (bits >= 8) { bits -= 8; out += (char)((acc >> bits) & 0xFF); }
    }
    return true;
}

// ---------------------------------------------------------------- الإعدادات المسبقة للتأخير
// paced=false: يُرسَل فور وصول الإطار (أقل تأخير).  paced=true: مخزن جتر على جهة الإرسال
// بإيقاع ثابت 10ms (يمتص تكتلات المصدر مقابل تأخير ثابت = prebuf).
struct Preset { const char* name; bool paced; int prebuf; int maxQ; };
inline const Preset& preset(int i) {
    static const Preset P[4] = {
        { "فوري",    false, 0,  4  },   // 10ms إطار، بلا مخزن
        { "منخفض",   true,  2,  8  },   // ≈20ms
        { "متوازن",  true,  5,  16 },   // ≈50ms (مثل jitter الأدنى في مكتبة Telegram)
        { "ثابت",    true,  12, 40 },   // ≈120ms (مثل ptime المجموعات)
    };
    return P[i < 0 ? 0 : (i > 3 ? 3 : i)];
}

// ================================================================ Engine: المخزن + المعالجة + VAD
class Engine {
public:
    using Sink = std::function<bool(const int16_t*, size_t)>;
    struct Stats {
        uint64_t fedSamples = 0, sentFrames = 0, droppedFrames = 0, underruns = 0, sinkFail = 0;
        float levelDb = -120.f; bool speaking = false; int queueMs = 0; uint32_t maxSendUs = 0;
    };

    ~Engine() { stop(); }

    void configure(int presetIdx, float gain, bool gate) {
        presetIdx_.store(presetIdx); gain_.store(std::max(0.f, std::min(4.f, gain))); gate_.store(gate);
    }
    void setMuted(bool m) { muted_.store(m); }
    bool muted() const { return muted_.load(); }
    bool running() const { return run_.load(); }

    bool start(Sink s) {
        if (run_.load()) return false;
        { std::lock_guard<std::mutex> lk(m_); sink_ = std::move(s); head_ = 0; count_ = 0; rs_.reset(); }
        resetStats();
        run_.store(true);
        th_ = std::thread([this] { loop(); });
        return true;
    }

    void stop() {
        if (!run_.exchange(false)) { if (th_.joinable()) th_.join(); return; }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
    }

    // يُستدعى من خيط الصوت (Agora). خفيف: إعادة تقطيع + إعادة تعيين معدل + دفع للمخزن.
    void feed(const int16_t* pcm, int n, int sr) {
        if (!run_.load(std::memory_order_relaxed) || !pcm || n <= 0 || sr < 4000 || sr > 192000) return;
        std::lock_guard<std::mutex> lk(m_);
        tmp_.clear();
        rs_.process(pcm, n, sr, tmp_);
        for (int16_t s : tmp_) {
            if (count_ == kRingCap) { head_ = (head_ + 1) % kRingCap; count_--; dropSamples_++; }
            ring_[(head_ + count_) % kRingCap] = s; count_++;
        }
        fed_ += (uint64_t)n;
        if (!preset(presetIdx_.load()).paced) cv_.notify_one();
    }

    Stats stats() const {
        Stats s;
        s.fedSamples = fed_.load(); s.sentFrames = sent_.load();
        s.droppedFrames = dropped_.load() + dropSamples_.load() / kFrame;
        s.underruns = under_.load(); s.sinkFail = fail_.load();
        s.levelDb = level_.load(); s.speaking = speaking_.load();
        s.queueMs = (int)(queuedSamples_.load() * 1000 / kRate); s.maxSendUs = maxUs_.load();
        return s;
    }

private:
    // مُعيد معدل خطّي متدفق (كافٍ للصوت البشري؛ 48k يمرّ بدون تغيير)
    struct Resampler {
        double pos = 0; int16_t prev = 0; bool have = false; int inRate = 0;
        void reset() { pos = 0; have = false; inRate = 0; }
        void process(const int16_t* in, int n, int sr, std::vector<int16_t>& out) {
            if (sr == kRate) { out.insert(out.end(), in, in + n); inRate = sr; have = false; pos = 0; return; }
            if (sr != inRate) { inRate = sr; pos = 0; have = false; }
            if (!have) { prev = in[0]; have = true; }
            const double step = (double)sr / (double)kRate;
            double p = pos;
            auto at = [&](long i) -> double { return i == 0 ? (double)prev : (double)in[i - 1]; };
            for (;;) {
                long i = (long)std::floor(p);
                if (i + 1 > n) break;
                double f = p - (double)i;
                double v = at(i) * (1.0 - f) + at(i + 1) * f;
                out.push_back((int16_t)std::lrint(v));
                p += step;
            }
            prev = in[n - 1];
            pos = p - (double)n;
        }
    };

    void resetStats() {
        fed_ = 0; sent_ = 0; dropped_ = 0; dropSamples_ = 0; under_ = 0; fail_ = 0;
        level_ = -120.f; speaking_ = false; queuedSamples_ = 0; maxUs_ = 0;
        gateG_ = 1.f; vadAbove_ = 0; vadHold_ = 0;
    }

    void trimLocked(int keepFrames) {                      // يسقط الأقدم حتى يبقى keepFrames
        int keep = std::max(0, keepFrames) * kFrame;
        if (count_ > keep) {
            int drop = count_ - keep; drop -= drop % kFrame;
            if (drop > 0) { head_ = (head_ + drop) % kRingCap; count_ -= drop; dropped_ += (uint64_t)(drop / kFrame); }
        }
    }
    void popLocked(int16_t* out) {
        for (int i = 0; i < kFrame; i++) out[i] = ring_[(head_ + i) % kRingCap];
        head_ = (head_ + kFrame) % kRingCap; count_ -= kFrame;
    }

    void emit(int16_t* fr) {
        // 1) مستوى + VAD قبل أي تعديل (مثل audioLevelsUpdated في tgcalls)
        double acc = 0; for (int i = 0; i < kFrame; i++) { double v = fr[i] / 32768.0; acc += v * v; }
        float db = (float)(10.0 * std::log10(acc / kFrame + 1e-12));
        level_.store(db);
        if (db > kVadDb) { if (vadAbove_ < 1000) vadAbove_++; if (vadAbove_ >= 2) vadHold_ = kVadHold; }
        else { vadAbove_ = 0; if (vadHold_ > 0) vadHold_--; }
        bool sp = vadHold_ > 0; speaking_.store(sp);
        // 2) كتم + مستوى + بوابة ضوضاء بمنحدر خطي داخل الإطار + ليميتر
        const float g = muted_.load() ? 0.f : gain_.load();
        const bool gateOn = gate_.load();
        const float tgt = (gateOn && !sp) ? 0.f : 1.f;
        const float g0 = gateOn ? gateG_ : 1.f, g1 = tgt; gateG_ = g1;
        for (int i = 0; i < kFrame; i++) {
            float gg = g0 + (g1 - g0) * ((float)(i + 1) / (float)kFrame);
            fr[i] = toS16(softLimit((fr[i] / 32768.0f) * g * gg));
        }
        // 3) الإرسال + قياس زمنه
        Sink s; { std::lock_guard<std::mutex> lk(m_); s = sink_; }
        if (!s) return;
        auto t0 = std::chrono::steady_clock::now();
        bool ok = s(fr, (size_t)kFrame);
        auto us = (uint32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        if (us > maxUs_.load()) maxUs_.store(us);
        if (ok) sent_++; else fail_++;
    }

    void loop() {
#ifdef __APPLE__
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
        using clk = std::chrono::steady_clock;
        std::vector<int16_t> fr(kFrame);
        auto next = clk::now();
        bool primed = false;
        while (run_.load()) {
            const Preset& P = preset(presetIdx_.load());
            if (!P.paced) {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait_for(lk, std::chrono::milliseconds(20), [&] { return !run_.load() || count_ >= kFrame; });
                if (!run_.load()) break;
                while (count_ >= kFrame && run_.load()) {
                    if (count_ > P.maxQ * kFrame) trimLocked(1);   // سقف التأخير: يُفحص قبل كل إطار (مستقبِل بطيء)
                    popLocked(fr.data()); queuedSamples_.store(count_);
                    lk.unlock(); emit(fr.data()); lk.lock();
                }
                queuedSamples_.store(count_);
                primed = false; next = clk::now();
                continue;
            }
            next += std::chrono::milliseconds(10);
            auto now = clk::now();
            if (next < now - std::chrono::milliseconds(50)) next = now;   // تأخرنا كثيراً: أعد المزامنة
            std::this_thread::sleep_until(next);
            std::unique_lock<std::mutex> lk(m_);
            int frames = count_ / kFrame;
            if (!primed) { if (frames >= std::max(1, P.prebuf)) primed = true; else { queuedSamples_.store(count_); continue; } }
            if (frames > P.prebuf + 3 || frames > P.maxQ) { trimLocked(P.prebuf + 1); frames = count_ / kFrame; }
            if (frames <= 0) { under_++; primed = false; queuedSamples_.store(count_); continue; }
            popLocked(fr.data()); queuedSamples_.store(count_);
            lk.unlock(); emit(fr.data());
        }
    }

    static constexpr float kVadDb = -48.f;   // عتبة الكلام
    static constexpr int   kVadHold = 25;    // 250ms بعد آخر صوت

    std::atomic<bool> run_{false};
    std::atomic<int> presetIdx_{1};
    std::atomic<float> gain_{1.f};
    std::atomic<bool> gate_{false}, muted_{false};
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::thread th_;
    Sink sink_;
    std::vector<int16_t> ring_ = std::vector<int16_t>(kRingCap);
    int head_ = 0, count_ = 0;
    std::vector<int16_t> tmp_;
    Resampler rs_;
    float gateG_ = 1.f; int vadAbove_ = 0, vadHold_ = 0;
    std::atomic<uint64_t> fed_{0}, sent_{0}, dropped_{0}, dropSamples_{0}, under_{0}, fail_{0};
    std::atomic<float> level_{-120.f};
    std::atomic<bool> speaking_{false};
    std::atomic<int> queuedSamples_{0};
    std::atomic<uint32_t> maxUs_{0};
};

// ================================================================ Link: عميل TCP للجسر (أسطر نصية)
// بروتوكول الأسطر:  CMD arg1 arg2 …  (النصوص الحرة بـ Base64)
//  الأداة→الجسر : HELLO 1 | JOIN <chat> <payload> | LEAVE | MUTE 0/1 | PING <n>
//  الجسر→الأداة : HELLO 1 <name> | PARAMS <b64> | OK | ERR <b64> | STATE <b64> | PONG <n>
class Link {
public:
    using LineCb = std::function<void(const std::string&)>;
    ~Link() { close(); }

    bool open(const std::string& addr, int timeoutMs, LineCb onLine, std::string& err) {
        close();
        auto c = addr.rfind(':');
        if (c == std::string::npos || c == 0 || c + 1 >= addr.size()) { err = "عنوان الجسر يجب أن يكون host:port"; return false; }
        std::string host = addr.substr(0, c), port = addr.substr(c + 1);
        struct addrinfo hints; std::memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        if (realGai()(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) { err = "تعذّر حلّ عنوان الجسر"; return false; }
        int fd = -1;
        for (auto* p = res; p; p = p->ai_next) {
            fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (fd < 0) continue;
            int fl = fcntl(fd, F_GETFL, 0); fcntl(fd, F_SETFL, fl | O_NONBLOCK);
            int r = realConnect()(fd, p->ai_addr, p->ai_addrlen);
            if (r != 0 && errno == EINPROGRESS) {
                struct pollfd pf = { fd, POLLOUT, 0 };
                if (poll(&pf, 1, timeoutMs) == 1) {
                    int e = 0; socklen_t l = sizeof e; getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l);
                    r = e == 0 ? 0 : -1;
                } else r = -1;
            }
            if (r == 0) break;
            ::close(fd); fd = -1;
        }
        freeaddrinfo(res);
        if (fd < 0) { err = "تعذّر الاتصال بالجسر (" + addr + ")"; return false; }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        fd_ = fd; onLine_ = std::move(onLine); run_.store(true);
        rd_ = std::thread([this] { readLoop(); });
        return true;
    }

    bool send(const std::string& line) {
        std::lock_guard<std::mutex> lk(wm_);
        if (fd_ < 0) return false;
        std::string s = line + "\n"; size_t off = 0;
        while (off < s.size()) {
#ifdef MSG_NOSIGNAL
            ssize_t n = ::send(fd_, s.data() + off, s.size() - off, MSG_NOSIGNAL);
#else
            ssize_t n = ::send(fd_, s.data() + off, s.size() - off, 0);
#endif
            if (n < 0) { if (errno == EAGAIN || errno == EINTR) { struct pollfd pf = { fd_, POLLOUT, 0 }; poll(&pf, 1, 200); continue; } return false; }
            off += (size_t)n;
        }
        return true;
    }

    bool isOpen() const { return run_.load() && fd_ >= 0; }

    void close() {
        run_.store(false);
        { std::lock_guard<std::mutex> lk(wm_); if (fd_ >= 0) ::shutdown(fd_, SHUT_RDWR); }
        if (rd_.joinable() && std::this_thread::get_id() != rd_.get_id()) rd_.join();
        std::lock_guard<std::mutex> lk(wm_);
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    }

private:
    void readLoop() {
        std::string buf; char tmp[2048];
        while (run_.load()) {
            struct pollfd pf = { fd_, POLLIN, 0 };
            int pr = poll(&pf, 1, 200);
            if (pr < 0 && errno != EINTR) break;
            if (pr <= 0) continue;
            ssize_t n = ::recv(fd_, tmp, sizeof tmp, 0);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) break;
            if (n < 0) continue;
            buf.append(tmp, (size_t)n);
            size_t nl;
            while ((nl = buf.find('\n')) != std::string::npos) {
                std::string line = buf.substr(0, nl); buf.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty() && onLine_) onLine_(line);
            }
            if (buf.size() > (1u << 20)) break;   // سطر ضخم غير منطقي
        }
        run_.store(false);
        if (onLine_) onLine_("CLOSED");
    }
    int fd_ = -1; std::atomic<bool> run_{false}; std::thread rd_; std::mutex wm_; LineCb onLine_;
};

// ================================================================ Session: غلاف C API لـ NTgCalls
struct Diag { std::string text; };

#if DS_HAS_NTGCALLS
class Session {
public:
    static constexpr int64_t kDefaultChat = 1;

    static const char* resName(ntg_result r) {
        switch (r) {
            case NTG_OK: return "OK";
            case NTG_ERR_NULL_POINTER: return "NULL_POINTER";
            case NTG_ERR_RTC: return "RTC";
            case NTG_ERR_SDP_PARSE: return "SDP_PARSE";
            case NTG_ERR_TRANSPORT_PARSE: return "TRANSPORT_PARSE";
            case NTG_ERR_RTMP_STREAMING_UNSUPPORTED: return "RTMP_STREAMING_UNSUPPORTED";
            case NTG_ERR_CONNECTION: return "CONNECTION";
            case NTG_ERR_CONNECTION_NOT_FOUND: return "CONNECTION_NOT_FOUND";
            case NTG_ERR_CONNECTION_ERROR: return "CONNECTION_ERROR";
            case NTG_ERR_CRYPTO_ERROR: return "CRYPTO_ERROR";
            case NTG_ERR_TELEGRAM_SERVER_ERROR: return "TELEGRAM_SERVER_ERROR";
            case NTG_ERR_RTC_CONNECTION_NEEDED: return "RTC_CONNECTION_NEEDED";
            case NTG_ERR_INVALID_PARAMS: return "INVALID_PARAMS";
            case NTG_ERR_SIGNALING: return "SIGNALING";
            case NTG_ERR_SIGNALING_ERROR: return "SIGNALING_ERROR";
            case NTG_ERR_SIGNALING_UNSUPPORTED: return "SIGNALING_UNSUPPORTED";
            case NTG_ERR_MEDIA: return "MEDIA";
            case NTG_ERR_FILE_ERROR: return "FILE_ERROR";
            case NTG_ERR_FFMPEG_ERROR: return "FFMPEG_ERROR";
            case NTG_ERR_SHELL_ERROR: return "SHELL_ERROR";
            case NTG_ERR_MEDIA_DEVICE_ERROR: return "MEDIA_DEVICE_ERROR";
            default: return "UNKNOWN";
        }
    }
    static std::string fail(const char* what, ntg_result r) {
        const char* le = ntg_last_error();
        std::string s = std::string(what) + " → " + resName(r) + " (" + std::to_string((int)r) + ")";
        if (le && *le) { s += ": "; s += le; }
        return s;
    }

    ~Session() { close(); }

    bool open(int64_t chat, std::string& err) {
        std::lock_guard<std::mutex> lk(m_);
        if (h_) return true;
        h_ = ntg_instance_create();
        if (!h_) { err = "ntg_instance_create فشل"; const char* le = ntg_last_error(); if (le && *le) err += std::string(": ") + le; return false; }
        chat_ = chat;
        ntg_on_connection_change_callback(h_, &Session::cbConn, this);
        ntg_on_stream_end_callback(h_, &Session::cbEnd, this);
        ntg_on_remote_source_change_callback(h_, &Session::cbRemote, this);
        connState_ = -1; streamEnd_ = 0; remoteChanges_ = 0;
        return true;
    }

    void close() {
        std::lock_guard<std::mutex> lk(m_);
        active_.store(false);
        if (h_) { ntg_stop(h_, chat_); ntg_instance_destroy(h_); h_ = nullptr; }
    }

    bool createCall(std::string& payload, std::string& err) {
        std::lock_guard<std::mutex> lk(m_);
        if (!h_) { err = "الجلسة غير مفتوحة"; return false; }
        char* out = nullptr;
        ntg_result r = ntg_create_call(h_, chat_, &out);
        if (r != NTG_OK) { err = fail("ntg_create_call", r); return false; }
        payload = out ? out : ""; if (out) ntg_string_free(out);
        return true;
    }

    // src: 0 = EXTERNAL (إطارات من الأداة) · 1 = FILE (PCM خام s16le) · 2 = FFMPEG (ملف/رابط)
    bool setSources(int src, const std::string& input, bool rxMeter, std::string& err) {
        std::lock_guard<std::mutex> lk(m_);
        if (!h_) { err = "الجلسة غير مفتوحة"; return false; }
        std::vector<char> in(input.begin(), input.end()); in.push_back('\0');
        ntg_audio_description mic; std::memset(&mic, 0, sizeof mic);
        mic.media_source = src == 1 ? NTG_MEDIA_SOURCE_FILE : (src == 2 ? NTG_MEDIA_SOURCE_FFMPEG : NTG_MEDIA_SOURCE_EXTERNAL);
        mic.sample_rate = kRate; mic.channel_count = 1;
        mic.input = src == 0 ? nullptr : in.data(); mic.keep_open = false;
        ntg_media_description md; std::memset(&md, 0, sizeof md); md.microphone = &mic;
        ntg_result r = ntg_set_stream_sources(h_, chat_, NTG_STREAM_MODE_CAPTURE, md);
        if (r != NTG_OK) { err = fail("ntg_set_stream_sources(capture)", r); return false; }
        if (rxMeter) {   // مراقبة الاستقبال: نطلب إطارات التشغيل لنقيس مستواها فقط
            ntg_audio_description spk; std::memset(&spk, 0, sizeof spk);
            spk.media_source = NTG_MEDIA_SOURCE_EXTERNAL; spk.sample_rate = kRate; spk.channel_count = 1;
            ntg_media_description pd; std::memset(&pd, 0, sizeof pd); pd.speaker = &spk;
            r = ntg_set_stream_sources(h_, chat_, NTG_STREAM_MODE_PLAYBACK, pd);
            if (r != NTG_OK) { err = fail("ntg_set_stream_sources(playback)", r); return false; }
            ntg_on_frames_callback(h_, &Session::cbFrames, this);
        }
        return true;
    }

    bool connect(const std::string& params, std::string& err) {
        std::lock_guard<std::mutex> lk(m_);
        if (!h_) { err = "الجلسة غير مفتوحة"; return false; }
        ntg_result r = ntg_connect(h_, chat_, params.c_str(), false);
        if (r != NTG_OK) { err = fail("ntg_connect", r); return false; }
        active_.store(true);
        return true;
    }

    // مسار ساخن: يُستدعى من خيط المحرك فقط، بدون قفل ثقيل.
    bool sendPcm(const int16_t* pcm, size_t n) {
        ntg_instance* h = h_;
        if (!h || !active_.load(std::memory_order_relaxed)) return false;
        ntg_frame_data fd; std::memset(&fd, 0, sizeof fd);
        fd.absolute_capture_timestamp_ms = nowMs();
        return ntg_send_external_frame(h, chat_, NTG_STREAM_DEVICE_MICROPHONE,
                                       (const uint8_t*)pcm, n * sizeof(int16_t), fd) == NTG_OK;
    }

    void stopCall() { std::lock_guard<std::mutex> lk(m_); active_.store(false); if (h_) ntg_stop(h_, chat_); }

    bool setMuted(bool mute, std::string& err) {
        std::lock_guard<std::mutex> lk(m_);
        if (!h_) return false;
        bool out = false;
        ntg_result r = mute ? ntg_mute(h_, chat_, &out) : ntg_unmute(h_, chat_, &out);
        if (r != NTG_OK) { err = fail(mute ? "ntg_mute" : "ntg_unmute", r); return false; }
        return true;
    }
    bool setPaused(bool pause, std::string& err) {
        std::lock_guard<std::mutex> lk(m_);
        if (!h_) return false;
        bool out = false;
        ntg_result r = pause ? ntg_pause(h_, chat_, &out) : ntg_resume(h_, chat_, &out);
        if (r != NTG_OK) { err = fail(pause ? "ntg_pause" : "ntg_resume", r); return false; }
        return true;
    }

    double cpu() {
        std::lock_guard<std::mutex> lk(m_);
        double v = -1; if (h_ && ntg_cpu_usage(h_, &v) != NTG_OK) v = -1; return v;
    }

    int connState() const { return connState_.load(); }
    int streamEnds() const { return streamEnd_.load(); }
    int remoteChanges() const { return remoteChanges_.load(); }
    uint64_t rxFrames() const { return rxFrames_.load(); }
    float rxLevelDb() const { return rxLevel_.load(); }

    std::string diagnostics() {
        std::string o;
        const char* v = ntg_get_version(); o += std::string("الإصدار: ") + (v ? v : "?") + "\n";
        ntg_protocol p; std::memset(&p, 0, sizeof p);
        if (ntg_get_protocol(&p) == NTG_OK) {
            o += "البروتوكول: layer " + std::to_string(p.min_layer) + ".." + std::to_string(p.max_layer) +
                 " · udp_p2p=" + (p.udp_p2p ? "نعم" : "لا") + " · reflector=" + (p.udp_reflector ? "نعم" : "لا") + "\n";
            if (p.library_versions_len) {
                o += "نسخ المكتبات: ";
                for (size_t i = 0; i < p.library_versions_len && i < 6; i++) { if (i) o += ", "; o += p.library_versions[i] ? p.library_versions[i] : ""; }
                o += "\n";
            }
            ntg_protocol_free(&p);
        }
        ntg_media_devices d; std::memset(&d, 0, sizeof d);
        if (ntg_get_media_devices(&d) == NTG_OK) {
            o += "الأجهزة: مايك " + std::to_string(d.microphone_len) + " · مكبر " + std::to_string(d.speaker_len) +
                 " · كاميرا " + std::to_string(d.camera_len) + " · شاشة " + std::to_string(d.screen_len) + "\n";
            ntg_media_devices_free(&d);
        }
        char* pg = nullptr;
        if (ntg_ping(&pg) == NTG_OK && pg) { o += std::string("Ping: ") + pg + "\n"; ntg_string_free(pg); }
        std::lock_guard<std::mutex> lk(m_);
        if (h_) {
            double c = -1; if (ntg_cpu_usage(h_, &c) == NTG_OK) { char b[64]; std::snprintf(b, sizeof b, "CPU: %.1f%%\n", c); o += b; }
            ntg_call_type ct; if (ntg_get_call_type(h_, chat_, &ct) == NTG_OK) {
                static const char* N[] = { "مجموعة", "صادرة", "واردة", "P2P", "مؤتمر" }; o += std::string("نوع المكالمة: ") + N[(int)ct % 5] + "\n"; }
            ntg_connection_mode cm; if (ntg_get_connection_mode(h_, chat_, &cm) == NTG_OK) {
                static const char* N[] = { "لا شيء", "RTC", "STREAM", "RTMP" }; o += std::string("وضع الاتصال: ") + N[(int)cm % 4] + "\n"; }
            ntg_media_state ms; std::memset(&ms, 0, sizeof ms);
            if (ntg_get_state(h_, chat_, &ms) == NTG_OK) { o += std::string("الحالة: ") + (ms.muted ? "مكتوم" : "غير مكتوم") + "\n"; ntg_media_state_free(&ms); }
            uint64_t t = 0; if (ntg_time(h_, chat_, NTG_STREAM_MODE_CAPTURE, &t) == NTG_OK) o += "زمن البث: " + std::to_string(t) + "\n";
        } else o += "(لا توجد جلسة مفتوحة الآن)\n";
        return o;
    }

private:
    static void cbConn(ntg_instance*, int64_t, ntg_connection_info st, void* u) { ((Session*)u)->connState_.store((int)st.state); }
    static void cbEnd(ntg_instance*, int64_t, ntg_stream_type, ntg_stream_device, void* u) { ((Session*)u)->streamEnd_++; }
    static void cbRemote(ntg_instance*, int64_t, ntg_remote_source, void* u) { ((Session*)u)->remoteChanges_++; }
    static void cbFrames(ntg_instance*, int64_t, ntg_stream_mode mode, ntg_stream_device, const ntg_frame* fr, size_t n, void* u) {
        if (mode != NTG_STREAM_MODE_PLAYBACK || !fr) return;
        Session* s = (Session*)u;
        for (size_t k = 0; k < n; k++) {
            if (!fr[k].data || fr[k].data_len < 2) continue;
            const int16_t* p = (const int16_t*)fr[k].data; size_t m = fr[k].data_len / 2;
            double acc = 0; for (size_t i = 0; i < m; i++) { double v = p[i] / 32768.0; acc += v * v; }
            s->rxLevel_.store((float)(10.0 * std::log10(acc / (double)m + 1e-12)));
            s->rxFrames_++;
        }
    }
    std::mutex m_; ntg_instance* h_ = nullptr; int64_t chat_ = kDefaultChat;
    std::atomic<bool> active_{false};
    std::atomic<int> connState_{-1}, streamEnd_{0}, remoteChanges_{0};
    std::atomic<uint64_t> rxFrames_{0}; std::atomic<float> rxLevel_{-120.f};
};
#else
class Session {   // نسخة بلا مكتبة: كل شيء يعيد «غير مرتبطة»
public:
    static constexpr int64_t kDefaultChat = 1;
    bool open(int64_t, std::string& e) { e = "NTgCalls غير مرتبطة بهذي النسخة (ضع libs/libntgcalls.a ثم أعد البناء)"; return false; }
    void close() {}
    bool createCall(std::string&, std::string& e) { e = "غير مرتبطة"; return false; }
    bool setSources(int, const std::string&, bool, std::string& e) { e = "غير مرتبطة"; return false; }
    bool connect(const std::string&, std::string& e) { e = "غير مرتبطة"; return false; }
    bool sendPcm(const int16_t*, size_t) { return false; }
    void stopCall() {}
    bool setMuted(bool, std::string&) { return false; }
    bool setPaused(bool, std::string&) { return false; }
    double cpu() { return -1; }
    int connState() const { return -1; }
    int streamEnds() const { return 0; }
    int remoteChanges() const { return 0; }
    uint64_t rxFrames() const { return 0; }
    float rxLevelDb() const { return -120.f; }
    std::string diagnostics() { return "NTgCalls غير مرتبطة بهذي النسخة.\n"; }
};
#endif

// ================================================================ Controller: واجهة الأداة
enum Phase { PhIdle = 0, PhStarting, PhBridge, PhJoining, PhConnecting, PhLive, PhFailed, PhStopping };

struct Config {
    int mode = 0;                 // 0 = RTMP مباشر · 1 = جسر المحادثة الصوتية (Pyrogram)
    std::string rtmpUrl;          // rtmps://…/مفتاح البث
    std::string bridgeAddr;       // host:port
    std::string chatRef;          // @username / رقم / رابط دعوة — يفسّره الجسر
    int source = 0;               // 0 صوت الروم · 1 ملف RAW (s16le/48k/mono) · 2 FFmpeg (ملف/رابط)
    std::string input;            // مسار/رابط للمصدرين 1 و2
    int preset = 1;
    float gain = 1.0f;
    bool gate = false;
    bool rxMeter = false;
    int connectWaitMs = 0;        // 0 = تلقائي (RTMP 8ث · جسر 25ث) — للاختبارات فقط
};

struct Snapshot {
    int phase = PhIdle; bool confirmed = false; bool muted = false;
    Engine::Stats eng; int pipeLatencyMs = 0; int bridgeRttMs = -1; double cpu = -1;
    int connState = -1; int remoteChanges = 0; uint64_t rxFrames = 0; float rxLevelDb = -120.f;
    std::string lastError;
};

class Controller {
public:
    ~Controller() { stop(); }

    void setConfig(const Config& c) {
        { std::lock_guard<std::mutex> lk(cm_); cfg_ = c; }
        eng_.configure(c.preset, c.gain, c.gate);
    }
    Config config() const { std::lock_guard<std::mutex> lk(cm_); return cfg_; }

    bool wantsRoom() const { return roomFeed_.load(std::memory_order_relaxed); }
    void feedRoom(const int16_t* pcm, int n, int sr) { if (roomFeed_.load(std::memory_order_relaxed)) eng_.feed(pcm, n, sr); }

    int phase() const { return phase_.load(); }
    bool busy() const { int p = phase_.load(); return p != PhIdle && p != PhFailed; }

    void start() {
        std::unique_lock<std::mutex> life(lifeM_, std::try_to_lock);   // stop() جارٍ؟ تجاهل الضغطة بدل تجميد الواجهة
        if (!life.owns_lock() || busy()) return;
        if (worker_.joinable()) worker_.join();
        abort_.store(false); { std::lock_guard<std::mutex> lk(cm_); lastErr_.clear(); }
        confirmed_.store(false); rttMs_.store(-1);
        phase_.store(PhStarting);
        worker_ = std::thread([this] { run(); });
    }

    void stop() {
        std::lock_guard<std::mutex> life(lifeM_);
        if (phase_.load() == PhIdle && !worker_.joinable()) return;
        abort_.store(true); wcv_.notify_all();
        if (worker_.joinable()) worker_.join();
        phase_.store(PhIdle);
    }

    void setMuted(bool m) {
        eng_.setMuted(m);
        std::string e; if (phase_.load() == PhLive) session_.setMuted(m, e);   // لا نقفل الواجهة أثناء ntg_connect
        if (link_.isOpen()) link_.send(std::string("MUTE ") + (m ? "1" : "0"));
    }
    bool muted() const { return eng_.muted(); }
    void setPaused(bool p) { std::string e; if (!session_.setPaused(p, e) && !e.empty()) log(e); }

    Snapshot snapshot() {
        Snapshot s; s.phase = phase_.load(); s.confirmed = confirmed_.load(); s.muted = eng_.muted();
        s.eng = eng_.stats(); s.bridgeRttMs = rttMs_.load(); s.cpu = cpuCache_.load();
        s.connState = session_.connState(); s.remoteChanges = session_.remoteChanges();
        s.rxFrames = session_.rxFrames(); s.rxLevelDb = session_.rxLevelDb();
        const Preset& P = preset(config().preset);
        s.pipeLatencyMs = P.paced ? P.prebuf * 10 : 10;
        { std::lock_guard<std::mutex> lk(cm_); s.lastError = lastErr_; }
        return s;
    }

    std::string diagnostics() { return session_.diagnostics(); }

    std::string logText() { std::lock_guard<std::mutex> lk(lm_); std::string o; for (auto& l : log_) { o += l; o += '\n'; } return o; }

private:
    void log(const std::string& s) {
        char ts[16]; time_t t = time(nullptr); struct tm tmv; localtime_r(&t, &tmv); std::strftime(ts, sizeof ts, "%H:%M:%S", &tmv);
        std::lock_guard<std::mutex> lk(lm_);
        log_.push_back(std::string(ts) + "  " + s); if (log_.size() > 40) log_.erase(log_.begin());
    }
    void fail(const std::string& e) { { std::lock_guard<std::mutex> lk(cm_); lastErr_ = e; } log("✗ " + e); phase_.store(PhFailed); }
    bool aborted() const { return abort_.load(); }

    void onLine(const std::string& line) {
        std::vector<std::string> w; { size_t i = 0; while (i < line.size()) { size_t j = line.find(' ', i); if (j == std::string::npos) j = line.size(); if (j > i) w.push_back(line.substr(i, j - i)); i = j + 1; } }
        if (w.empty()) return;
        std::string dec;
        if (w[0] == "PARAMS" && w.size() >= 2 && b64dec(w[1], dec)) { { std::lock_guard<std::mutex> lk(wm_); params_ = dec; gotParams_ = true; } wcv_.notify_all(); }
        else if (w[0] == "ERR") { std::string m = (w.size() >= 2 && b64dec(w[1], dec)) ? dec : "خطأ من الجسر"; { std::lock_guard<std::mutex> lk(wm_); bridgeErr_ = m; } wcv_.notify_all(); }
        else if (w[0] == "STATE" && w.size() >= 2 && b64dec(w[1], dec)) log("الجسر: " + dec);
        else if (w[0] == "PONG" && w.size() >= 2) { int64_t t0 = std::atoll(w[1].c_str()); rttMs_.store((int)std::max<int64_t>(0, nowMs() - t0)); }
        else if (w[0] == "HELLO") { std::string nm; if (w.size() >= 3) b64dec(w[2], nm); log("الجسر جاهز: " + nm); { std::lock_guard<std::mutex> lk(wm_); hello_ = true; } wcv_.notify_all(); }
        else if (w[0] == "CLOSED") { { std::lock_guard<std::mutex> lk(wm_); bridgeClosed_ = true; } wcv_.notify_all(); }
    }

    bool waitFor(std::function<bool()> pred, int ms) {
        std::unique_lock<std::mutex> lk(wm_);
        return wcv_.wait_for(lk, std::chrono::milliseconds(ms), [&] { return pred() || aborted(); }) && !aborted();
    }

    void run() {
        Config c = config(); std::string err;
        { std::lock_guard<std::mutex> lk(wm_); params_.clear(); gotParams_ = false; bridgeErr_.clear(); hello_ = false; bridgeClosed_ = false; }
        log(std::string("بدء — ") + (c.mode == 0 ? "RTMP مباشر" : "جسر المحادثة الصوتية") + " — مصدر " + (c.source == 0 ? "صوت الروم" : c.source == 1 ? "ملف RAW" : "FFmpeg"));

        if (c.source != 0 && c.input.empty()) { fail("حدّد مسار/رابط الملف للمصدر المختار"); return; }
        if (c.mode == 0 && c.rtmpUrl.compare(0, 4, "rtmp") != 0) { fail("رابط RTMP يجب أن يبدأ بـ rtmp:// أو rtmps://"); return; }

        int64_t chat = Session::kDefaultChat;
        if (c.mode == 1 && !c.chatRef.empty() && c.chatRef.find_first_not_of("-0123456789") == std::string::npos) chat = std::atoll(c.chatRef.c_str());
        if (!session_.open(chat, err)) { fail(err); return; }
        if (aborted()) { cleanup(); return; }

        std::string payload, params;
        if (c.mode == 1) {
            phase_.store(PhBridge);
            if (c.bridgeAddr.empty()) { fail("اكتب عنوان الجسر host:port"); cleanup(); return; }
            if (c.chatRef.empty()) { fail("اكتب مرجع المحادثة (@username أو رقم أو رابط)"); cleanup(); return; }
            std::string addr = c.bridgeAddr, token;   // الصيغة: host:port أو host:port#رمز_سري
            { auto h = addr.find('#'); if (h != std::string::npos) { token = addr.substr(h + 1); addr = addr.substr(0, h); } }
            if (!link_.open(addr, 5000, [this](const std::string& l) { onLine(l); }, err)) { fail(err); cleanup(); return; }
            link_.send(token.empty() ? std::string("HELLO 1") : "HELLO 1 " + b64enc(token));
            if (!waitFor([&] { return hello_ || bridgeClosed_ || !bridgeErr_.empty(); }, 4000) || !hello_) {
                if (!aborted()) { std::string be; { std::lock_guard<std::mutex> lk(wm_); be = bridgeErr_; } fail(be.empty() ? "الجسر لا يردّ (HELLO)" : "الجسر رفض: " + be); }
                cleanup(); return;
            }
        }

        phase_.store(PhJoining);
        if (!session_.createCall(payload, err)) { fail(err); cleanup(); return; }
        if (!session_.setSources(c.source, c.input, c.rxMeter, err)) { fail(err); cleanup(); return; }

        if (c.mode == 1) {
            log("أُرسل payload الانضمام إلى الجسر (" + std::to_string(payload.size()) + " بايت)");
            if (!link_.send("JOIN " + b64enc(c.chatRef) + " " + b64enc(payload))) { fail("فشل إرسال JOIN"); cleanup(); return; }
            if (!waitFor([&] { return gotParams_ || !bridgeErr_.empty() || bridgeClosed_; }, 30000)) { if (!aborted()) fail("انتهت مهلة انتظار الجسر (30ث)"); cleanup(); return; }
            bool got; { std::lock_guard<std::mutex> lk(wm_); params = params_; err = bridgeErr_; got = gotParams_; }
            if (!got) { fail(err.empty() ? "أُغلق الجسر قبل الردّ" : "الجسر: " + err); cleanup(); return; }
        } else {
            params = c.rtmpUrl;
        }

        phase_.store(PhConnecting);
        if (!session_.connect(params, err)) { fail(err); cleanup(); return; }

        // انتظار تأكيد الاتصال: RTC يتطلبه؛ RTMP قد لا يصدر حدثاً فنكتفي بنجاح ntg_connect
        int waitMs = c.connectWaitMs > 0 ? c.connectWaitMs : (c.mode == 1 ? 25000 : 8000);
        auto t0 = std::chrono::steady_clock::now();
        while (!aborted()) {
            int st = session_.connState();
            if (st == 1) { confirmed_.store(true); break; }
            if (st == 2 || st == 3 || st == 4) { fail(std::string("فشل الاتصال (") + (st == 2 ? "FAILED" : st == 3 ? "TIMEOUT" : "CLOSED") + ")"); cleanup(); return; }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(waitMs)) {
                if (c.mode == 1) { fail("لم يتأكد الاتصال خلال 25ث"); cleanup(); return; }
                log("لا حدث اتصال من المكتبة (RTMP) — نكمل بدون تأكيد"); break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (aborted()) { cleanup(); return; }

        if (c.source == 0) {   // مصدر الأداة: شغّل المحرك ووجّهه إلى ntg_send_external_frame
            eng_.configure(c.preset, c.gain, c.gate);
            eng_.start([this](const int16_t* p, size_t n) { return session_.sendPcm(p, n); });
            roomFeed_.store(true);
        }
        phase_.store(PhLive); log(confirmed_.load() ? "✓ البث يعمل (مؤكَّد من المكتبة)" : "✓ البث يعمل (غير مؤكَّد)");

        int64_t lastCpu = 0, lastPing = 0;
        while (!aborted()) {
            int st = session_.connState();
            if (confirmed_.load() && (st == 2 || st == 3 || st == 4)) { fail("انقطع الاتصال أثناء البث"); cleanup(); return; }
            if (c.mode == 1 && !link_.isOpen()) { fail("انقطع الجسر"); cleanup(); return; }
            int64_t t = nowMs();
            if (t - lastCpu > 2000) { cpuCache_.store(session_.cpu()); lastCpu = t; }
            if (c.mode == 1 && t - lastPing > 2000) { link_.send("PING " + std::to_string(t)); lastPing = t; }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        phase_.store(PhStopping);
        cleanup();
        phase_.store(PhIdle);
    }

    void cleanup() {
        roomFeed_.store(false);
        eng_.stop();
        if (link_.isOpen()) { link_.send("LEAVE"); std::this_thread::sleep_for(std::chrono::milliseconds(150)); }
        link_.close();
        session_.stopCall();
        session_.close();
        log("أُوقف");
    }

    mutable std::mutex cm_; Config cfg_; std::string lastErr_;
    Engine eng_; Session session_; Link link_;
    std::mutex lifeM_; std::thread worker_; std::atomic<bool> abort_{false};
    std::atomic<int> phase_{PhIdle}; std::atomic<bool> roomFeed_{false}, confirmed_{false};
    std::atomic<int> rttMs_{-1}; std::atomic<double> cpuCache_{-1};
    std::mutex wm_; std::condition_variable wcv_;
    std::string params_, bridgeErr_; bool gotParams_ = false, hello_ = false, bridgeClosed_ = false;
    std::mutex lm_; std::vector<std::string> log_;
};

} // namespace dsntg
