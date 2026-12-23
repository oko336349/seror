// اختبار محرك ntg_core.hpp على لينكس: المنطق الخالص + الجلسة (مكتبة محاكاة) + الجسر الحقيقي tools/tg_bridge.py --dry-run
#include <cassert>
#include <csignal>
#include <iostream>
#include <random>
#include <sys/wait.h>
#include "../ntg/ntg_core.hpp"
#include "mock_ntgcalls.hpp"

using namespace dsntg;
using Clock = std::chrono::steady_clock;
static int gFail = 0, gPass = 0;
#define CHECK(c, msg) do { if (c) { gPass++; } else { gFail++; std::cout << "  ✗ FAIL: " << msg << "  (" #c ")\n"; } } while (0)
static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
static void section(const char* s) { std::cout << "\n== " << s << " ==\n"; }

static std::vector<int16_t> sine(double hz, double amp, int sr, int n, double phase0 = 0) {
    std::vector<int16_t> v(n);
    for (int i = 0; i < n; i++) v[i] = (int16_t)std::lrint(amp * 32767.0 * std::sin(phase0 + 2 * M_PI * hz * i / sr));
    return v;
}

struct Collector {
    std::mutex m; std::vector<int16_t> pcm; std::vector<Clock::time_point> t; int slowMs = 0;
    Engine::Sink sink() { return [this](const int16_t* p, size_t n) { if (slowMs) sleepMs(slowMs); std::lock_guard<std::mutex> lk(m); pcm.insert(pcm.end(), p, p + n); t.push_back(Clock::now()); return true; }; }
};

static void feedRealtime(Engine& e, const std::vector<int16_t>& x, int sr, int chunk) {
    int chunkMs = chunk * 1000 / sr;
    for (size_t o = 0; o + chunk <= x.size(); o += chunk) { e.feed(x.data() + o, chunk, sr); sleepMs(chunkMs); }
}

static void testBase64() {
    section("Base64 + payload JSON");
    std::mt19937 rng(7); bool ok = true;
    for (int len = 0; len < 300; len++) {
        std::string s; for (int i = 0; i < len; i++) s += (char)(rng() & 0xFF);
        std::string d; if (!b64dec(b64enc(s), d) || d != s) { ok = false; break; }
    }
    CHECK(ok, "رحلة ذهاب وإياب لبيانات عشوائية 0..299 بايت");
    std::string j = "{\"a\":\"سلام \\\"x\\\"\",\"n\":[1,2]}\n", d;
    CHECK(b64dec(b64enc(j), d) && d == j, "JSON عربي مع علامات اقتباس وسطر جديد");
    CHECK(b64enc("") == "" && b64enc("f") == "Zg==" && b64enc("fo") == "Zm8=" && b64enc("foo") == "Zm9v", "متجهات RFC4648");
    CHECK(b64enc(std::string("\xff\xfe\xfd", 3)) == "//79", "بايتات عالية");
}

static void testPassthroughAndLimiter() {
    section("Engine: تمرير 48k + مستوى + ليميتر + كتم");
    { Engine e; Collector c; e.configure(0, 1.f, false); e.start(c.sink());
      auto x = sine(1000, 0.5, 48000, 480 * 60); feedRealtime(e, x, 48000, 480); sleepMs(80); e.stop();
      CHECK(c.pcm.size() == x.size(), "كل الإطارات وصلت: " + std::to_string(c.pcm.size()) + "/" + std::to_string(x.size()));
      int maxd = 0; for (size_t i = 0; i < std::min(c.pcm.size(), x.size()); i++) maxd = std::max(maxd, std::abs(c.pcm[i] - x[i]));
      CHECK(maxd <= 1, "العينات سليمة (فرق أقصى " + std::to_string(maxd) + " LSB)");
      auto st = e.stats(); CHECK(st.droppedFrames == 0 && st.sinkFail == 0, "لا إسقاط ولا فشل إرسال"); }
    { Engine e; Collector c; e.configure(0, 4.f, false); e.start(c.sink());
      auto x = sine(1000, 0.9, 48000, 480 * 30); feedRealtime(e, x, 48000, 480); sleepMs(60); e.stop();
      int mx = 0; for (auto v : c.pcm) mx = std::max(mx, (int)std::abs(v));
      CHECK(mx <= 32767 && mx > 31000, "تقوية x4 على 0.9: القمة " + std::to_string(mx) + " (≤32767 وبلا التفاف)");
      bool mono = true; for (float v = 0; v < 6; v += 0.01f) if (softLimit(v + 0.01f) < softLimit(v)) mono = false;
      CHECK(mono && softLimit(0.5f) == 0.5f && softLimit(-0.5f) == -0.5f && softLimit(10.f) < 1.0001f, "الليميتر رتيب ويمرّر ما دون 0.85 كما هو"); }
    { Engine e; Collector c; e.configure(0, 1.f, false); e.start(c.sink());
      auto x = sine(500, 0.5, 48000, 480 * 20);
      e.setMuted(true); feedRealtime(e, x, 48000, 480); sleepMs(40);
      size_t n1 = 0; { std::lock_guard<std::mutex> lk(c.m); n1 = c.pcm.size(); }
      int nz = 0; for (size_t i = 0; i < n1; i++) nz += c.pcm[i] != 0;
      CHECK(nz == 0 && n1 > 0, "الكتم: كل العينات أصفار والتوقيت مستمر");
      e.setMuted(false); feedRealtime(e, x, 48000, 480); sleepMs(40); e.stop();
      int nz2 = 0; for (size_t i = n1; i < c.pcm.size(); i++) nz2 += c.pcm[i] != 0;
      CHECK(nz2 > 1000, "إلغاء الكتم يعيد الصوت"); }
}

static void testResample() {
    section("Engine: إعادة أخذ العينات إلى 48k (خطّي متدفق)");
    struct T { int sr; } ts[] = { {44100}, {32000}, {16000}, {8000} };
    for (auto t : ts) {
        Engine e; Collector c; e.configure(0, 1.f, false); e.start(c.sink());
        int chunk = t.sr / 100; auto x = sine(1000, 0.6, t.sr, t.sr);   // ثانية واحدة
        feedRealtime(e, x, t.sr, chunk); sleepMs(80); e.stop();
        int n = (int)c.pcm.size(); int cross = 0; int mx = 0;
        for (int i = 1; i < n; i++) { if (c.pcm[i - 1] <= 0 && c.pcm[i] > 0) cross++; mx = std::max(mx, (int)std::abs(c.pcm[i])); }
        double secs = n / 48000.0;
        CHECK(n > 46500 && n <= 48100, std::to_string(t.sr) + "→48k: الطول " + std::to_string(n) + " عينة");
        CHECK(std::fabs(cross / secs - 1000.0) < 8.0, std::to_string(t.sr) + "→48k: التردد ≈ " + std::to_string((int)(cross / secs)) + "Hz (المطلوب 1000)");
        CHECK(mx > 0.55 * 32767 && mx < 0.65 * 32767, std::to_string(t.sr) + "→48k: السعة محفوظة (" + std::to_string(mx) + ")");
    }
    { // استمرارية الطور عبر حدود الكتل (لا نقرات): أكبر قفزة بين عينتين متجاورتين
        Engine e; Collector c; e.configure(0, 1.f, false); e.start(c.sink());
        auto x = sine(300, 0.5, 44100, 44100 / 2); feedRealtime(e, x, 44100, 441); sleepMs(60); e.stop();
        int mj = 0; for (size_t i = 1; i < c.pcm.size(); i++) mj = std::max(mj, std::abs(c.pcm[i] - c.pcm[i - 1]));
        double ideal = 0.5 * 32767 * 2 * M_PI * 300 / 48000.0;
        CHECK(mj < ideal * 1.3, "لا نقرات عند حدود الكتل (أقصى قفزة " + std::to_string(mj) + " مقابل المثالي " + std::to_string((int)ideal) + ")");
    }
}

static void testVadGate() {
    section("VAD (كشف الكلام) + بوابة الضوضاء");
    Engine e; Collector c; e.configure(0, 1.f, true); e.start(c.sink());
    std::vector<int16_t> sil(480 * 50, 0), tone = sine(400, 0.3, 48000, 480 * 30);
    feedRealtime(e, sil, 48000, 480); CHECK(!e.stats().speaking, "الصمت ≠ كلام");
    size_t n0 = c.pcm.size();
    feedRealtime(e, tone, 48000, 480); sleepMs(30); CHECK(e.stats().speaking, "النغمة = كلام"); CHECK(e.stats().levelDb > -30 && e.stats().levelDb < -5, "المستوى بالديسيبل منطقي: " + std::to_string(e.stats().levelDb));
    int nz = 0; for (size_t i = n0 + 480 * 5; i < c.pcm.size(); i++) nz += c.pcm[i] != 0;
    CHECK(nz > 4000, "البوابة تفتح أثناء الكلام");
    feedRealtime(e, std::vector<int16_t>(480 * 10, 0), 48000, 480); sleepMs(10);
    CHECK(e.stats().speaking, "ما زال «يتكلم» خلال فترة الإبقاء 250ms");
    feedRealtime(e, std::vector<int16_t>(480 * 40, 0), 48000, 480); sleepMs(30);
    CHECK(!e.stats().speaking, "ينتهي الكلام بعد 250ms صمت");
    size_t n1 = c.pcm.size() - 480 * 10; int nz2 = 0; for (size_t i = n1; i < c.pcm.size(); i++) nz2 += c.pcm[i] != 0;
    CHECK(nz2 == 0, "البوابة مغلقة في الصمت"); e.stop();
}

static void testPacing() {
    section("Engine: مخزن الجتر المنتظم (Balanced) يمتص التكتلات");
    Engine e; Collector c; e.configure(2, 1.f, false); e.start(c.sink());
    int maxQ = 0; std::atomic<bool> done{false};
    std::thread mon([&] { while (!done) { maxQ = std::max(maxQ, e.stats().queueMs); sleepMs(2); } });
    auto x = sine(440, 0.4, 48000, 480 * 5 * 40);       // ثانيتان: دفعات 50ms كل 50ms
    for (size_t o = 0; o + 2400 <= x.size(); o += 2400) { e.feed(x.data() + o, 2400, 48000); sleepMs(50); }
    sleepMs(200); done = true; mon.join(); e.stop();
    std::vector<double> iv; for (size_t i = 1; i < c.t.size(); i++) iv.push_back(std::chrono::duration<double, std::milli>(c.t[i] - c.t[i - 1]).count());
    // تجاهل الفترة الأولى (التهيئة) وآخر 25 إطاراً (التفريغ)
    double mean = 0; int k = 0; for (size_t i = 15; i + 25 < iv.size(); i++) { mean += iv[i]; k++; } mean /= std::max(1, k);
    double var = 0; for (size_t i = 15; i + 25 < iv.size(); i++) var += (iv[i] - mean) * (iv[i] - mean); double sd = std::sqrt(var / std::max(1, k));
    auto st = e.stats();
    CHECK(std::fabs(mean - 10.0) < 1.0, "الفاصل بين الإطارات ≈10ms (متوسط " + std::to_string(mean) + ")");
    CHECK(sd < 4.0, "انتظام الإيقاع (انحراف " + std::to_string(sd) + "ms) رغم أن المصدر يصل دفعات 50ms");
    CHECK(st.underruns <= 3, "نقص مخزن (حافة دقيقة: دفعات 50ms مقابل مخزن 50ms): " + std::to_string(st.underruns));
    CHECK(maxQ <= 100, "المخزن محدود (أقصى " + std::to_string(maxQ) + "ms)");
    CHECK(c.pcm.size() >= x.size() - 480 * 12, "لا ضياع: " + std::to_string(c.pcm.size()) + " من " + std::to_string(x.size()));
}

static void testBoundedLatency() {
    section("Engine: تأخير محدود عند الفيض وعند بطء الإرسال");
    { Engine e; Collector c; e.configure(1, 1.f, false); e.start(c.sink());   // منخفض: maxQ=8
      int maxQ = 0; auto x = sine(440, 0.4, 48000, 480 * 200);
      for (size_t o = 0; o + 960 <= x.size() && o < 480 * 200; o += 960) { e.feed(x.data() + o, 960, 48000); maxQ = std::max(maxQ, e.stats().queueMs); sleepMs(10); }   // ضعف السرعة الحقيقية
      sleepMs(100); e.stop(); auto st = e.stats();
      CHECK(st.droppedFrames > 20, "إسقاط عند تغذية 2× من الزمن الحقيقي: " + std::to_string(st.droppedFrames));
      CHECK(maxQ <= 100, "التأخير لا ينمو (أقصى " + std::to_string(maxQ) + "ms)"); }
    { Engine e; Collector c; c.slowMs = 25; e.configure(0, 1.f, false); e.start(c.sink());   // فوري + مستقبِل بطيء
      int maxQ = 0; auto x = sine(440, 0.4, 48000, 480 * 100);
      for (int i = 0; i < 100; i++) { e.feed(x.data() + i * 480, 480, 48000); maxQ = std::max(maxQ, e.stats().queueMs); sleepMs(10); }
      sleepMs(100); auto st = e.stats(); e.stop();
      CHECK(st.droppedFrames > 10, "إسقاط عند بطء المستقبِل: " + std::to_string(st.droppedFrames));
      CHECK(maxQ <= 60, "المخزن لا يتجاوز سقف «فوري» (أقصى " + std::to_string(maxQ) + "ms من 40+10)");
      CHECK(st.maxSendUs >= 20000, "قياس أقصى زمن إرسال: " + std::to_string(st.maxSendUs) + "µs"); }
}

static bool waitPhase(Controller& c, int ph, int ms) { for (int i = 0; i < ms / 10; i++) { if (c.phase() == ph) return true; sleepMs(10); } return c.phase() == ph; }
static bool waitFail(Controller& c, int ms) { return waitPhase(c, PhFailed, ms); }

static pid_t spawnBridge(int port, const char* token) {
    std::cout.flush(); fflush(nullptr);
    pid_t p = fork();
    if (p == 0) {
        if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) _exit(126);
        std::string ps = std::to_string(port);
        if (token) execlp("python3", "python3", "../tools/tg_bridge.py", "--dry-run", "--bind", "127.0.0.1", "--port", ps.c_str(), "--token", token, (char*)nullptr);
        else execlp("python3", "python3", "../tools/tg_bridge.py", "--dry-run", "--bind", "127.0.0.1", "--port", ps.c_str(), (char*)nullptr);
        _exit(127);
    }
    for (int i = 0; i < 100; i++) {   // انتظر فتح المنفذ
        Link l; std::string e; if (l.open("127.0.0.1:" + std::to_string(port), 200, [](const std::string&) {}, e)) { l.close(); break; }
        sleepMs(50);
    }
    return p;
}
static void killBridge(pid_t p) { kill(p, SIGTERM); int st; waitpid(p, &st, 0); }

static void testControllerRtmp() {
    section("Controller + NTgCalls(محاكاة): RTMP مباشر");
    mock().reset();
    Controller c; Config cfg; cfg.mode = 0; cfg.rtmpUrl = "rtmps://dc4-1.rtmp.t.me/s/SECRET-KEY"; cfg.source = 0; cfg.preset = 0; cfg.connectWaitMs = 400;
    c.setConfig(cfg); c.start();
    CHECK(waitPhase(c, PhLive, 3000), "يصل إلى حالة Live");
    { std::lock_guard<std::mutex> lk(mock().m);
      CHECK(mock().connectParams == cfg.rtmpUrl, "ntg_connect استلم رابط RTMP كما هو");
      CHECK(mock().capSource == NTG_MEDIA_SOURCE_EXTERNAL && mock().capRate == 48000 && mock().capCh == 1, "مصدر EXTERNAL بـ 48k أحادي");
      CHECK(mock().createCalls == 1, "ntg_create_call مرة واحدة"); }
    CHECK(c.snapshot().confirmed, "الاتصال مؤكَّد من حدث المكتبة");
    CHECK(c.wantsRoom(), "الأداة تطلب صوت الروم الآن");
    auto x = sine(700, 0.4, 48000, 480 * 80);
    for (int i = 0; i < 80; i++) { c.feedRoom(x.data() + i * 480, 480, 48000); sleepMs(10); }
    sleepMs(60);
    { std::lock_guard<std::mutex> lk(mock().m);
      CHECK(mock().frames >= 70, "وصلت إطارات إلى ntg_send_external_frame: " + std::to_string(mock().frames));
      CHECK(mock().lastFrameLen == 960, "حجم الإطار 960 بايت = 10ms");
      CHECK(!mock().wrongDevice, "الجهاز = MICROPHONE"); }
    c.setMuted(true); sleepMs(40);
    { std::lock_guard<std::mutex> lk(mock().m); CHECK(mock().muteCalls == 1, "الكتم وصل إلى ntg_mute"); }
    auto sn = c.snapshot(); CHECK(sn.muted && sn.cpu >= 0, "اللقطة: مكتوم + CPU=" + std::to_string(sn.cpu));
    std::string dg = c.diagnostics();
    CHECK(dg.find("mock-1.0") != std::string::npos && dg.find("layer 92") != std::string::npos && dg.find("CPU: 3.5%") != std::string::npos, "التشخيص يعرض الإصدار والبروتوكول والـ CPU");
    c.stop();
    CHECK(c.phase() == PhIdle && !c.wantsRoom(), "الإيقاف: Idle ولا تغذية");
    { std::lock_guard<std::mutex> lk(mock().m); CHECK(mock().stopCalls >= 1, "ntg_stop استُدعي"); }
    CHECK(c.logText().find("أُوقف") != std::string::npos, "السجل يحوي «أُوقف»");
    // إعادة التشغيل بعد الإيقاف
    mock().reset(); c.setConfig(cfg); c.start(); CHECK(waitPhase(c, PhLive, 3000), "إعادة التشغيل تعمل"); c.stop();

    section("RTMP بلا حدث اتصال: يكمل «غير مؤكَّد»");
    mock().reset(); mock().autoConnect = false; c.setConfig(cfg); c.start();
    CHECK(waitPhase(c, PhLive, 3000) && !c.snapshot().confirmed, "Live بلا تأكيد"); c.stop();
}

static void testFailures() {
    section("حالات الفشل: رسائل واضحة بلا تعليق");
    { mock().reset(); mock().failConnect = NTG_ERR_RTMP_STREAMING_UNSUPPORTED;
      Controller c; Config cfg; cfg.rtmpUrl = "rtmps://x/y"; cfg.connectWaitMs = 300; c.setConfig(cfg); c.start();
      CHECK(waitFail(c, 3000), "خطأ ntg_connect → Failed");
      auto s = c.snapshot();
      CHECK(s.lastError.find("ntg_connect") != std::string::npos && s.lastError.find("RTMP_STREAMING_UNSUPPORTED") != std::string::npos && s.lastError.find("mock: rtmp") != std::string::npos, "الرسالة تحمل الاسم + الرمز + ntg_last_error: " + s.lastError);
      c.stop(); CHECK(c.phase() == PhIdle, "الإيقاف بعد الفشل نظيف"); }
    { Controller c; Config cfg; cfg.rtmpUrl = "http://not-rtmp"; c.setConfig(cfg); c.start(); CHECK(waitFail(c, 1000) && c.snapshot().lastError.find("rtmp") != std::string::npos, "رابط غير RTMP يُرفض مبكراً"); c.stop(); }
    { Controller c; Config cfg; cfg.rtmpUrl = "rtmps://x/y"; cfg.source = 1; c.setConfig(cfg); c.start(); CHECK(waitFail(c, 1000), "مصدر ملف بلا مسار يُرفض"); c.stop(); }
    { mock().reset(); mock().failCreate = NTG_ERR_CONNECTION; Controller c; Config cfg; cfg.rtmpUrl = "rtmps://x/y"; c.setConfig(cfg); c.start(); CHECK(waitFail(c, 3000) && c.snapshot().lastError.find("ntg_create_call") != std::string::npos, "فشل ntg_create_call"); c.stop(); }
    { mock().reset(); Controller c; Config cfg; cfg.mode = 1; cfg.bridgeAddr = "127.0.0.1:1"; cfg.chatRef = "@x"; c.setConfig(cfg); c.start(); CHECK(waitFail(c, 6000) && c.snapshot().lastError.find("الجسر") != std::string::npos, "جسر غير متاح: " + c.snapshot().lastError); c.stop(); }
    { Controller c; Config cfg; cfg.mode = 1; c.setConfig(cfg); c.start(); CHECK(waitFail(c, 1500), "جسر بلا عنوان"); c.stop(); }
}

static void testBridgeE2E() {
    section("الجسر الحقيقي (tools/tg_bridge.py --dry-run) ↔ Controller ↔ NTgCalls(محاكاة)");
    pid_t br = spawnBridge(17788, nullptr);
    mock().reset();
    Controller c; Config cfg; cfg.mode = 1; cfg.bridgeAddr = "127.0.0.1:17788"; cfg.chatRef = "@voice_room"; cfg.source = 0; cfg.preset = 2; c.setConfig(cfg); c.start();
    CHECK(waitPhase(c, PhLive, 8000), "انضمام عبر الجسر ثم Live؛ الحالة=" + std::to_string(c.phase()) + " " + c.snapshot().lastError);
    { std::lock_guard<std::mutex> lk(mock().m);
      CHECK(mock().connectParams.find("\"dry_run\": true") != std::string::npos, "ntg_connect استلم params القادمة من الجسر");
      CHECK(mock().connectParams.find("\"chat\": \"@voice_room\"") != std::string::npos, "الجسر استلم مرجع المحادثة بسلامة (Base64)");
      CHECK(mock().connectParams.find("\"ssrc\": 4242") != std::string::npos, "الجسر قرأ ssrc من payload الذي أنشأته المكتبة"); }
    CHECK(c.snapshot().confirmed, "الاتصال مؤكَّد");
    for (int i = 0; i < 300 && c.snapshot().bridgeRttMs < 0; i++) sleepMs(10);
    CHECK(c.snapshot().bridgeRttMs >= 0 && c.snapshot().bridgeRttMs < 100, "RTT للجسر: " + std::to_string(c.snapshot().bridgeRttMs) + "ms");
    c.setMuted(true); sleepMs(100); { std::lock_guard<std::mutex> lk(mock().m); CHECK(mock().muteCalls == 1, "الكتم محلي + ntg_mute"); }
    auto x = sine(300, 0.4, 48000, 480 * 120);
    for (int i = 0; i < 120; i++) { c.feedRoom(x.data() + i * 480, 480, 48000); sleepMs(10); }
    { std::lock_guard<std::mutex> lk(mock().m); CHECK(mock().frames >= 60, "الإطارات المشغّلة بالمسار المنتظم وصلت: " + std::to_string(mock().frames)); }
    c.stop(); CHECK(c.phase() == PhIdle, "إيقاف نظيف");
    // الجسر ينهي الجلسة ويقبل اتصالاً جديداً بعد المغادرة
    mock().reset(); c.setConfig(cfg); c.start(); CHECK(waitPhase(c, PhLive, 8000), "اتصال ثانٍ بنفس الجسر بعد المغادرة"); c.stop();
    killBridge(br);

    section("الجسر: رمز سري");
    br = spawnBridge(17789, "s3cr3t");
    { mock().reset(); Controller c2; Config k = cfg; k.bridgeAddr = "127.0.0.1:17789"; c2.setConfig(k); c2.start();
      CHECK(waitFail(c2, 6000) && c2.snapshot().lastError.find("رفض") != std::string::npos, "بلا رمز → مرفوض: " + c2.snapshot().lastError); c2.stop(); }
    { mock().reset(); Controller c2; Config k = cfg; k.bridgeAddr = "127.0.0.1:17789#wrong"; c2.setConfig(k); c2.start();
      CHECK(waitFail(c2, 6000), "رمز خاطئ → مرفوض"); c2.stop(); }
    { mock().reset(); Controller c2; Config k = cfg; k.bridgeAddr = "127.0.0.1:17789#s3cr3t"; c2.setConfig(k); c2.start();
      CHECK(waitPhase(c2, PhLive, 8000), "الرمز الصحيح → Live"); c2.stop(); }
    killBridge(br);
}

int main() {
    std::cout << "ntg_core test — g++ " << __VERSION__ << "\n";
    testBase64(); testPassthroughAndLimiter(); testResample(); testVadGate(); testPacing(); testBoundedLatency();
    testControllerRtmp(); testFailures(); testBridgeE2E();
    std::cout << "\n=============================\nنجح: " << gPass << "   فشل: " << gFail << "\n";
    return gFail ? 1 : 0;
}
